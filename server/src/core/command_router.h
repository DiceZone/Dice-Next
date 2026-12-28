#pragma once
#include "../service/feedback_service.h"
#include "common/auto_cleanup.h"
#include "common/log_reply.h"
#include "help_similarity.h"
#include "core/identity/seal_id.h"
#include "core/log_roll_stats.h"
#include "core/command_spacing.h"
#include "../common/legacy_conf_value.h"
#include "../common/legacy_lua_event.h"
#include "../common/legacy_model.h"
#include "../common/session_deck.h"
#include "../common/legacy_deck_generator.h"
// ─── Dice!Next v3.0.0 — Command Router ───────────────────────
// Routes incoming messages to dice engine, reply system, etc.
// Faithfully implements original Dice! command set (.r .coc .dnd etc.)
//
// Every user-facing string goes through I18n: the router resolves the
// reply locale once per message (LocaleResolver, "platform default +
// overridable") and passes it to each handler, which looks up text via
// tr(locale, key, args). No hardcoded natural-language strings here.

#include "../adapter/adapter_interface.h"
#include "../common/qq_rich_reply.h"
#include "../common/qq_sn_banner.h"
#include "../common/arith_expression.h"
#include "../common/sample_template.h"
#include "../common/check_reply.h"
#include "../common/check_rules.h"
#include "../common/legacy_check_replies.h"
#include "../common/libcurl_http.h"
#include "../common/bounded_regex.h"
#include "../adapter/adapter_manager.h"
#include "../core/dice/dice_engine.h"
#include "../core/dice/roll_command_parser.h"
#include "../core/dice/madness_data.h"
#include "../core/dice/coc7r_rules.h"
#include "../core/reply/reply_manager.h"
#include "character/card_store.h"
#include "character/coc7_expressions.h"
#include "../service/identity_email_service.h"
#include "deck/card_deck.h"
#include "../storage/legacy_message_keys.h"
#include "../storage/legacy_reply_import_safety.h"
#include "../storage/command_shortcut_store.h"
#include "../storage/database.h"
#include "rules_lock.h"
#include "check_roll_override.h"
#include "card_text.h"
#include "master_delivery.h"
#include "command_prefix_policy.h"
#include "legacy_clock_command.h"
#include "legacy_command_arguments.h"
#include "../service/notice_manager.h"   // B：通知系统（权限变更等推送给骰主）
#include "../service/legacy_punish.h"    // 原版被踢/禁言拉黑与清群退场文案
#include "../service/sensitive_word_filter.h"
#include "../service/cloud_card_service.h"

#include <sqlite_orm/sqlite_orm.h>
#include <ctime>
#include <chrono>
#include <functional>
#include "../config/config_manager.h"
#include "../config/scoped_settings.h"
#include "../common/logger.h"
#include "../common/markdown.h"
#include "../common/version.h"
#include "../common/bot_message.h"
#include "../common/message_break.h"
#include "../common/utils.h"
#include "../platform/system_info.h"
#include "../i18n/i18n.h"
#include "../common/card_sheet_format.h"
#include "../i18n/locale_resolver.h"
#include "../service/log_service.h"
#include "../service/live_log_service.h"
#include "../service/image_host.h"
#include "../service/ai_translate.h"   // 阶段三：.lang AI 翻译语言
#include "persona/persona_manager.h"
#include <onedice/onedice.h>
#include <dicescript/dicescript.h>

#include <functional>
#include <regex>
#include <memory>
#include <atomic>
#include <mutex>
#include <random>
#include <drogon/HttpAppFramework.h>   // .dismiss 随机延时退群用事件循环定时器
#include <variant>
#include <sstream>
#include <optional>
#include <map>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <cctype>
#include <algorithm>
#include <array>
#include <iterator>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <fstream>
#include <filesystem>
#include <limits>
#include <yaml-cpp/yaml.h>   // 解析 seal.gameSystem.newTemplateByYaml 的 YAML 模板

namespace dice {

// 路径 → UTF-8 窄串（Windows 上 .string() 走 ANSI 代码页，遇到 GBK 无映射字符
// （emoji 等文件名）抛 system_error「No mapping for the Unicode character…」——
// Server 2012/2016 启动即崩的根因（crash_*.txt 定位）。u8string 永不抛。
inline std::string u8str(const std::filesystem::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}


class CommandRouter {
public:
    feedback::Center& feedbackCenter() { return feedback_; }
    #include "feedback_commands.inc"
    void setLiveLogService(LiveLogService* service) { liveLogs_ = service; }
    CommandRouter(Database& db, ConfigManager& cfg, DiceEngine& engine,
                  I18n& i18n, LocaleResolver& resolver, CharacterCardStore& cards,
                  CardDeck& deck, AdapterManager& adapters, identity_email::Sender emailSender = {},
                  cloud_cards::Transport cloudTransport = {})
        : db_(db), cfg_(cfg), engine_(engine), i18n_(i18n), resolver_(resolver),
          cards_(cards), deck_(deck), adapters_(adapters), cloudCards_(db, cfg, cards, std::move(cloudTransport)), identityEmail_(std::move(emailSender)) {
        reloadSensitiveWordRules();
        cfg_.onConfigChanged([this] { reloadSensitiveWordRules(); });
    }

    void reloadSensitiveWordRules() {
        sensitiveWordMatcher_.replace(censor::load(cfg_));
    }

    // Binding codes must bypass chat persistence, plugin hooks and AI processing, even in a group.
    bool isIdentityEmailCommand(const Message& msg) const {
        auto body = commandBody(msg.content);
        if (!body) return false;
        std::istringstream input(*body); std::string cmd, sub, qq;
        input >> cmd >> sub >> qq;
        return toLower(cmd) == "bind" && (toLower(sub) == "qq" || toLower(sub) == "email" || toLower(sub) == "confirm");
    }

    /// Set the PersonaManager (called after construction from main.cpp).
    void setPersonaManager(PersonaManager* pm) { personaMgr_ = pm; }
    void setReplyManager(ReplyManager* manager) { replyManager_ = manager; }

    using LuaTaskExistsFn = std::function<bool(const std::string& name)>;
    using LuaTaskRunFn = std::function<bool(const std::string& name, std::string* error)>;
    void setLuaTaskBridge(LuaTaskExistsFn exists, LuaTaskRunFn run) {
        luaTaskExists_ = std::move(exists);
        luaTaskRun_ = std::move(run);
    }
    using ScheduledPluginCommandFn = std::function<bool(
        const std::string& adapterId, const std::string& platform, const std::string& targetType,
        const std::string& targetId, const std::string& command, std::string* error)>;
    void setScheduledPluginCommandBridge(ScheduledPluginCommandFn run) {
        scheduledPluginCommand_ = std::move(run);
    }
    // The two legacy notice commands used by DailyNews work for any uid passed
    // to eventMsg; other administrative commands need the bot's own identity.
    bool handleLegacyLuaNoticeEvent(const std::string& text, const std::string& platform,
                                    const std::string& adapterId) {
        const std::string body = trim(text);
        const std::string lower = toLower(body);
        constexpr const char* adminPrefix = ".admin notice ";
        constexpr const char* sendPrefix = ".send notice ";
        if (lower.rfind(adminPrefix, 0) == 0)
            return updateLegacyNoticeWindow(body.substr(std::char_traits<char>::length(adminPrefix)),
                                            platform, adapterId);
        if (lower.rfind(sendPrefix, 0) == 0)
            return sendLegacyNotice(body.substr(std::char_traits<char>::length(sendPrefix)), adapterId);
        return false;
    }
    /// 原版插件用骰娘自己的账号调用 eventMsg 时，指令以骰娘的身份执行（信任 255）。
    static bool actsAsBot(const Message& msg) {
        return msg.extra.is_object() && msg.extra.value("__plugin_self", false);
    }
    using LegacyEventHookFn = std::function<bool(const std::string& hook, const Message&, json& event)>;
    void setLegacyEventHook(LegacyEventHookFn fn) { legacyEventHook_ = std::move(fn); }
    bool legacyEvent(const std::string& hook, const Message& msg, json& event) const {
        return legacyEventHook_ && legacyEventHook_(hook, msg, event);
    }

    /// 智能化阶段D（工具调用）：按发送者的人物卡读取一个属性值（含关联属性/衍生值回退）。
    /// 供 AI function-calling 的 get_attr 工具使用。无卡/无此属性返回 nullopt。
    std::optional<int> aiGetAttr(const Message& msg, const std::string& name) {
        if (coc7rOn(msg)) return coc7rAttr(msg,name);
        std::string attr = CharacterCardStore::canonical(name);
        auto v = cards_.getAttr(msg.senderId, cardScope(msg), attr);
        if (!v) v = evalStrAttr(msg, attr);       // 关联属性表达式
        if (!v) v = derivedAttr(msg, attr);       // model.xml 衍生值
        if (!v && dndModeOn(msg)) v = dndDerivedValue(msg, name);
        return v;
    }

    /// AI 深化（工具写卡）：设置发送者人物卡的一个属性为绝对值（走 canonical 同义词归一，
    /// 与 aiGetAttr 一致）。供 AI function-calling 的 set_attr 工具使用。仅改本人卡。
    bool aiSetAttr(const Message& msg, const std::string& name, int value) {
        std::string attr = profileAttribute(msg,name);
        if (attr.empty()) return false;
        cards_.setAttr(msg.senderId, cardScope(msg), attr, value);
        return true;
    }

    /// SealDice temporary-variable bridge: personal override, group/rule default,
    /// and the effective side count used by a bare `d`.  An unset personal value
    /// is represented as 0, matching SealDice's Player.DiceSideNum semantics.
    std::array<int, 3> pluginDiceSides(const Message& msg) const {
        const std::string personalRaw = personalDefaultDice(msg);
        const std::string groupRaw = getGroupSetting(msg, "groupDefaultDice");
        const int personal = personalRaw.empty() ? 0 : parseIntOr(personalRaw, 0);
        const int group = groupRaw.empty() ? 100 : parseIntOr(groupRaw, 100);
        return {personal, group, personal > 0 ? personal : group};
    }

    // 本条消息回复的「类别」（供 AI 润色/翻译按覆盖范围过滤）。取值：
    //   roll(掷骰/检定) / deck(牌堆抽取) / fun(娱乐:jrrp/ti/li/name/favor/sleep) /
    //   plugin(规则包自定义指令) / ""(其它)。普通自定义回复(custom) 与 JS/Lua 插件(plugin)
    // 由 main.cpp 按来源另行分类。thread_local：handleMessage
    // 与调用方（main.cpp 出站前）在同一线程，无竞态。
    inline static thread_local std::string s_replyCat;
    const std::string& lastReplyCategory() const { return s_replyCat; }
    bool lastReplyWasRoll() const { return s_replyCat == "roll"; }
    // 本条指令的结构化结果，形状与海豹 commandInfo 相同（cmd/rule/pcName/items）。
    // 随骰娘回复写进跑团日志；染色器的回声工坊导出据此生成 <dice>/<hitpoint> 动画行。
    // 暗骰不记：群里那条回执若带着点数，结果就从日志里漏出去了。
    inline static thread_local nlohmann::json s_cmdInfo;
    /// 取走本条指令的 commandInfo（没有则为 null）。须紧跟 handleMessage 调用，
    /// 之后插件钩子再执行指令会覆盖它。
    nlohmann::json takeCommandInfo() { nlohmann::json j = std::move(s_cmdInfo); s_cmdInfo = nullptr; return j; }
    /// 往本条的 commandInfo 追加一项；cmd 不同（或还没有）就换成新的一份。
    void addCommandInfoItem(const std::string& cmd, const std::string& rule, const std::string& pcName,
                            nlohmann::json item, nlohmann::json extra = nlohmann::json::object()) {
        if (!s_cmdInfo.is_object() || s_cmdInfo.value("cmd", std::string()) != cmd) {
            s_cmdInfo = nlohmann::json{{"cmd", cmd}, {"pcName", pcName}, {"items", nlohmann::json::array()}};
            if (!rule.empty()) s_cmdInfo["rule"] = rule;
            for (auto& [k, v] : extra.items()) s_cmdInfo[k] = v;
        }
        s_cmdInfo["items"].push_back(std::move(item));
    }
    inline static thread_local int shortcutDepth_ = 0;
    inline static thread_local int shortcutPersona_ = 0;
    inline static thread_local std::optional<int> shortcutNextPersona_;
    inline static thread_local bool shortcutHandled_ = false;
    inline static thread_local bool shortcutPlugin_ = false;
    inline static thread_local bool shortcutSuppressPrefix_ = false;
    inline static thread_local bool pluginFallbackEligible_ = false;
    inline static thread_local std::string shortcutPluginBody_;
    bool lastShortcutHandled() const { return shortcutHandled_; }
    bool lastShortcutWasPlugin() const { return shortcutPlugin_; }
    inline static thread_local std::vector<ProcessingSource> processingSources_;
    inline static thread_local bool processingPartial_ = false;
    const std::vector<ProcessingSource>& lastProcessingSources() const { return processingSources_; }
    bool lastProcessingPartial() const { return processingPartial_; }
    void rememberProcessingSources(std::vector<ProcessingSource> sources, bool partial = false) {
        processingSources_ = std::move(sources); processingPartial_ = partial;
    }
    void markLegacyHandled(std::vector<ProcessingSource> sources, bool partial = false) {
        shortcutHandled_ = true; shortcutPlugin_ = true;
        rememberProcessingSources(std::move(sources), partial);
    }
    // nullopt = no plugin matched; an empty string is a matched, deliberately
    // silent command. Never retry that command as an ordinary custom reply.
    using ShortcutPluginFn = std::function<std::optional<std::string>(const Message&, const std::string&)>;
    void setShortcutPluginBridge(ShortcutPluginFn fn) { shortcutPluginBridge_ = std::move(fn); }
    using LegacyMessageStageFn = std::function<std::optional<std::string>(const Message&)>;
    void setLegacyMessageStage(LegacyMessageStageFn fn) { legacyMessageStage_ = std::move(fn); }
    using LegacyLogEndFn = std::function<bool(const Message&, int)>;
    void setLegacyLogEndHook(LegacyLogEndFn fn) { legacyLogEndHook_ = std::move(fn); }
    inline static thread_local bool snAcknowledgment_ = false;
    bool lastReplyIsSnAcknowledgment() const { return snAcknowledgment_; }
    inline static thread_local std::shared_ptr<const qq_rich::Card> officialCard_;
    std::shared_ptr<const qq_rich::Card> lastOfficialCard() const { return officialCard_; }
    /// Official QQ has no group-card API. After .sn, later replies carry that
    /// card as their first line. Other platforms return empty and keep setGroupCard.
    std::string officialSnBannerStyle(const Message& msg) const {
        const auto settings = diceSettingsFor(msg);
        const auto it = settings.find("qq_sn_banner");
        return it != settings.end() && it->is_string() ? qq_sn::style(it->get<std::string>()) : "small_red";
    }
    std::string officialSnBanner(const Message& msg) {
        if (msg.platform != "qq_official" || msg.type == MessageType::kChannel) return {};
        if (officialSnBannerStyle(msg) == "off") return {};
        if (getUserSetting(msg, "snPinned") != "1" && getUserSetting(msg, "snTemplate").empty()
            && (!snAutoOn(msg) || !hasCurrentSnAttribute(msg)))
            return {};
        return compactSnCard(renderCurrentSn(msg));
    }
    std::string officialSnBannerColor(const Message& msg) const {
        const auto settings = diceSettingsFor(msg);
        const auto it = settings.find("qq_sn_color");
        return qq_sn::color(it != settings.end() && it->is_string() ? it->get<std::string>() : std::string());
    }
    std::string officialSnBannerTemplate(const Message& msg) const {
        const auto settings = diceSettingsFor(msg);
        const auto it = settings.find("qq_sn_template");
        return it != settings.end() && it->is_string() && qq_sn::validTemplate(it->get<std::string>())
            ? it->get<std::string>() : "> {sn}";
    }

    // One invocation owns its role selection, including nested shortcuts and NPC commands.
    // Never change the real sender for permissions, platform identity or private delivery.
    struct ReplyContext {
        const Message& actor;
        std::optional<Message> character{};
        const Message& subject() const { return character ? *character : actor; }
        void select(const Message& player) {
            if (player.senderId == actor.senderId) character.reset();
            else character = player;
        }
    };

    /// Process an incoming message and return the response (or empty string if no match).
    /// Called by adapter message callbacks.
    std::string handleMessage(const Message& msg,
                              std::optional<Locale> forcedLocale = std::nullopt) {
        ReplyContext reply{msg};
        return handleMessage(reply, forcedLocale);
    }

    std::string handleMessage(ReplyContext& reply, std::optional<Locale> forcedLocale = std::nullopt) {
        reply.character.reset();
        return dispatchMessage(reply.actor, forcedLocale, reply);
    }

private:
    std::string dispatchMessage(const Message& msg, std::optional<Locale> forcedLocale, ReplyContext& context) {
        auto messageContext = activeProcessingContext;
        messageContext.origin = dice::notice::messageOrigin(msg, adapters_);
        if (messageContext.trigger.empty()) messageContext.trigger = msg.content;
        ProcessingScope messageOriginScope(std::move(messageContext));
        // Each dispatch owns its outcome flags, including an ordinary message
        // generated by a plugin while a shortcut is executing.
        shortcutHandled_ = false; shortcutPlugin_ = false; shortcutSuppressPrefix_ = false;
        pluginFallbackEligible_ = false;
        processingSources_.clear();
        processingPartial_ = false;
        shortcutPluginBody_.clear();
        quoteOverride_.clear();   // reset per-message reply-quote override (#10)
        forwardNodes_.clear();    // reset per-message 合并转发节点 (#6)
        s_replyCat.clear();       // 每条消息重置回复类别
        s_cmdInfo = nullptr;      // 每条消息重置指令结构化结果
        officialCard_.reset();
        snAcknowledgment_ = false;
        const auto preservedPersona = shortcutNextPersona_; shortcutNextPersona_.reset();
        const int messagePersona = preservedPersona ? *preservedPersona :
            personaMgr_ ? activePersonaFor(msg, true) : i18n_.getActivePersonaId();
        auto personaScope = i18n_.scopedPersona(messagePersona);
        I18n::TemplateContextScope templateScope(
            [&](const std::string& key) {
                // Explicit arguments (including .rx's KP nick) still take precedence.
                if (key == "name") return std::optional<std::string>{displayName(context.subject())};
                if (key == "pcname") return std::optional<std::string>{pcNameOf(context.subject())};
                if (key == "pcnamew") return std::optional<std::string>{nickWrap(pcNameOf(context.subject()))};
                if (key == "pc" || key == "nick" || key.starts_with("char."))
                    return templateContextValue(context.subject(), key);
                return templateContextValue(context.actor, key);
            },
            [&](const std::string& key) { return templateContextLength(context.actor, key); });
        shortcutPersona_ = messagePersona;
        detectDiceBot(msg);       // 被动识别其他骰子的 .bot 横幅回执（须紧跟探测）
        recordBotProbe(msg);      // 记录本群 .bot 探测时间，作为识别的时间窗
        std::string text = trim(msg.content);
        if (text.empty()) return "";
        // Old Message/tape handlers can intercept normal messages and game rolls,
        // never credentials, recovery controls or blocked/disabled conversations.
        if (legacyMessageStage_ && !isBlocked(msg) && !isGroupLocked(msg) && !isGroupDisabled(msg)
            && groupFeatureEnabled(msg, "plugin")
            && !censor::blocks(sensitiveWordMatcher_.searchText(text).level, senderTrust(msg))) {
            const auto body = commandBody(text);
            const auto word = body ? toLower(splitCommand(*body).first) : std::string();
            static const std::set<std::string> protectedCommands = {"bot", "master", "mod", "plugin", "game", "log", "dismiss", "alias", "bind", "lang", "help"};
            if (!protectedCommands.count(word) && word.rfind("bot", 0) != 0 && (!body || !shortcut::invocation(*body))) if (auto reply = legacyMessageStage_(msg)) {
                shortcutHandled_ = true; shortcutPlugin_ = true; s_replyCat = "plugin";
                return *reply;
            }
        }

        // 好感度查询走原版的「无前缀关键词」习惯：整条消息恰为「好感 / 好感排行 /
        // 群内好感排行」时直接响应（不劫持其它含「好感」的消息）。操控类仍需前缀。
        if (text == "\xe5\xa5\xbd\xe6\x84\x9f" ||                                  // 好感
            text == "\xe5\xa5\xbd\xe6\x84\x9f\xe6\x8e\x92\xe8\xa1\x8c" ||          // 好感排行
            text == "\xe7\xbe\xa4\xe5\x86\x85\xe5\xa5\xbd\xe6\x84\x9f\xe6\x8e\x92\xe8\xa1\x8c") { // 群内好感排行
            if (isGroupLocked(msg) || (isGroupDisabled(msg))) return "";
            s_replyCat = "fun";
            return handleFavor(forcedLocale.value_or(resolver_.resolve(msg)), msg, text);
        }

        // 外置开 / 外置关（青果/原版：无前缀关键词，切换本群「外置模式」=停用内置
        // 指令、保留自定义回复）。简繁两形都接受。
        if (text == "\xe5\xa4\x96\xe7\xbd\xae\xe5\xbc\x80" ||                  // 外置开
            text == "\xe5\xa4\x96\xe7\xbd\xae\xe9\x96\x8b") {                 // 外置開
            if (isGroupLocked(msg)) return "";
            return handleExternalToggle(forcedLocale.value_or(resolver_.resolve(msg)), msg, true);
        }
        if (text == "\xe5\xa4\x96\xe7\xbd\xae\xe5\x85\xb3" ||                  // 外置关
            text == "\xe5\xa4\x96\xe7\xbd\xae\xe9\x97\x9c") {                 // 外置關
            if (isGroupLocked(msg)) return "";
            return handleExternalToggle(forcedLocale.value_or(resolver_.resolve(msg)), msg, false);
        }

        // 召唤词（无前缀唤醒，原版 strSummonWord）：消息以召唤词开头时等效于带前缀；
        // 仅有召唤词时回应 strSummonEmpty。config dice/summon_word，默认空（关闭）。
        std::string summon = cfg_.get<std::string>("dice/summon_word", std::string());
        bool summoned = false;
        if (!summon.empty() && text.rfind(summon, 0) == 0) {
            std::string after = trim(text.substr(summon.size()));
            if (after.empty()) {
                if (isGroupLocked(msg) || isGroupDisabled(msg)) return "";
                s_replyCat = "fun";
                return i18n_.tr(forcedLocale.value_or(resolver_.resolve(msg)),
                                "fun.summon_empty", {{"nick", displayName(msg)}});
            }
            summoned = true;
        }

        // Match against the configured command prefixes (hot-reloadable, multi).
        std::string matchedPrefix;
        std::optional<std::string> forcedCommandBody;
        if (summoned) {
            matchedPrefix = summon;
        } else {
            for (const auto& p : commandPrefixes()) {
                if (!p.empty() && text.rfind(p, 0) == 0) { matchedPrefix = p; break; }
            }
        }
        if (matchedPrefix.empty()) {
            // Keep the two familiar emergency prefixes for bot control and
            // dismiss even if an owner removes them from the configured list.
            forcedCommandBody = forcedSafetyCommandBody(text);
            if (!forcedCommandBody) {
                // Not a command — the caller checks custom replies for this message.
                return "";
            }
        }

        // Resolve which language to reply in for this message.
        // The Playground/test endpoint can force a locale to preview each language.
        Locale loc = forcedLocale.value_or(resolver_.resolve(msg));

        std::string cmd = forcedCommandBody
            ? *forcedCommandBody
            : trim(text.substr(matchedPrefix.size()));
        if (cmd.empty()) return "";

        // .dismiss is an operational escape hatch: it must remain available
        // while a group is .bot off or web-hard-locked.  Rule aliases are not
        // applied before it.  A hard lock means leave without a group message.
        auto [earlyCmd, earlyArgs] = splitCommand(cmd);
        if (shortcut::invocation(cmd) || toLower(earlyCmd) == "alias") {
            shortcutHandled_ = true;
            if (isBlocked(msg)) return "";
        }
        if (toLower(earlyCmd) == "dismiss")
            return handleDismiss(loc, earlyArgs, msg, isGroupLocked(msg));

        // Hard lock (web admin "彻底禁用"): EVERYTHING is silent, including .bot —
        // only the web panel can lift it. Stronger than .bot off.
        if (isGroupLocked(msg)) return "";
        // Literal operational gateway: never expand arbitrary commands or plugin aliases.
        if (toLower(earlyCmd) == "master") {
            if (!isMaster(msg)) return i18n_.tr(loc, "gate.not_master");
            if (auto censored = filterSensitiveCommand(loc, msg, text)) return *censored;
            return handleLegacyMaster(loc, earlyArgs, msg);
        }
        // Group-disabled gate (.bot off): bot controls work; an explicit
        // @ to this bot is a deliberate wake-up and may run commands again. A hard
        // web-admin lock was already handled above and is never bypassed.
        if (isGroupDisabled(msg) && !isAtSelf(msg) && toLower(cmd).rfind("bot", 0) != 0) {
            return "";
        }

        if (auto censored = filterSensitiveCommand(loc, msg, text)) return *censored;

        // Control commands must remain reachable even when the feature they
        // configure is disabled, and may not be rewritten by a rule alias.
        if (auto control = parseBotControlCommand(cmd); control && !control->feature.empty())
            return *tryHandleBot(loc, msg, cmd);

        std::string cmdL0 = toLower(cmd);
        // ── 规则包指令层：本群激活规则的 别名重写 + 自定义指令 + 屏蔽 ──
        if (auto rp = activeRulePack(msg);
            rp && (!rp->cmdAlias.empty() || !rp->disableCmds.empty() || !rp->customCmds.empty())) {
            if (!rp->cmdAlias.empty()) {
                auto [w, rest] = splitCommand(cmd);
                auto it = rp->cmdAlias.find(w);
                if (it != rp->cmdAlias.end()) cmd = it->second + (rest.empty() ? "" : " " + rest);
                else for (auto& [k, tgt] : rp->cmdAlias)
                    if (!k.empty() && cmd.rfind(k, 0) == 0) { cmd = tgt + cmd.substr(k.size()); break; }
                cmdL0 = toLower(cmd);
            }
            // 自定义指令（commands.add）。先于屏蔽判定，确保规则新增的指令
            // 不会被某条 disable 前缀误伤；按指令首词匹配（精确，其次忽略大小写）。
            if (!rp->customCmds.empty() && groupFeatureEnabled(msg, "plugin")) {
                auto [w, rest] = splitCommand(cmd);
                const std::string* tmpl = nullptr;
                if (auto it = rp->customCmds.find(w); it != rp->customCmds.end()) tmpl = &it->second;
                else { std::string wl = toLower(w); for (auto& [k, v] : rp->customCmds) if (toLower(k) == wl) { tmpl = &v; break; } }
                if (tmpl) {
                    if (auto outp = renderCustomCmd(*tmpl, msg, rest)) {
                        s_replyCat = "plugin";
                        return *outp;
                    }
                    return i18n_.tr(loc, "fun.rulecmd.fail", {{"cmd", w}});
                }
            }
            if (!rp->disableCmds.empty()) {
                std::string w = toLower(splitCommand(cmd).first);
                for (auto& d : rp->disableCmds)
                    if (w == d || cmdL0.rfind(d, 0) == 0) return "";   // 本规则屏蔽该指令 → 静默
            }
        }
        const bool botCmd = cmdL0.rfind("bot", 0) == 0;
        if (shortcutDepth_ > 0 && toLower(splitCommand(cmd).first) == "bind") {
            shortcutSuppressPrefix_ = true;
            return i18n_.tr(loc, "shortcut.invalid_target");
        }
        const bool privileged = isMaster(msg) || senderTrust(msg) >= 4;
        // 全局静默 (console DisabledGlobal)：非信任用户完全沉默；.bot / Master 例外。
        if (silentGlobal(msg) && !privileged && !botCmd) return "";
        // 外置模式 (停用指令)：停用内置指令，但返回 "" 让上层继续匹配自定义回复。
        // .bot / Master 例外（否则无法在群内恢复）。
        if (groupExternalMode(msg) && !isMaster(msg) && !botCmd) return "";
        // 全局 / 单群 单条命令停用 (.me/.jrrp/.draw/.help…)。
        {
            Locale gloc = forcedLocale.value_or(resolver_.resolve(msg));
            if (auto blocked = gateCommand(gloc, msg, cmdL0)) return *blocked;
        }

        // JS/Lua plugins register complete command words, while many legacy core
        // commands intentionally accept compact arguments by prefix (for example
        // `.ra侦查`). Give an enabled plugin that explicitly owns the incoming
        // word a chance before those compact parsers run; the host callback keeps
        // exact built-in command names reserved. Returning empty here continues
        // into main.cpp's normal plugin fallback chain and does not execute plugin
        // code twice.
        if (auto invocation = shortcut::invocation(cmd)) return handleShortcut(loc, *invocation, msg, forcedLocale, context);
        if (groupFeatureEnabled(msg, "plugin") && pluginCommandClaim_ && pluginCommandClaim_(msg, cmd)) {
            pluginFallbackEligible_ = true;
            if (shortcutDepth_ > 0) shortcutPluginBody_ = cmd;
            return "";
        }
        cmd = command_spacing::command(cmd);   // 插件没有登记这个词，再按省略空格的内置指令处理

        // 代骰: a roll/check command that @s a real person (not the bot / not @all)
        // is rolled from THAT person's perspective — their nick + character card.
        // Build a "perspective" message (sender = the @'d player; atList cleared so
        // it isn't re-interpreted as a target downstream) and prepend a note
        // crediting the代骰者. Non-roll commands keep the real sender (`msg`).
        const auto tgt = atTarget(msg);
        const bool proxied = !tgt.empty() && tgt != msg.senderId;
        std::optional<Message> mentioned;
        if (proxied) mentioned = playerView(msg, tgt);
        else if (!tgt.empty()) {
            mentioned = msg;
            mentioned->atList.clear();
        }
        const Message& pmsg = mentioned ? *mentioned : msg;
        auto CAT = [](const char* c, std::optional<std::string> r) { if (r) s_replyCat = c; return r; };
        auto RM = [&CAT](std::optional<std::string> r) { return CAT("roll", std::move(r)); };

        if (auto r = CAT("fun", tryHandleTableDice(loc, msg, cmd))) return *r;  // .jsr/.drl/.who/.rsr/.ek/.find（须在 .r 前）
        // Opposed rolls have two sides. Their main template describes the initiator.
        if (auto r = RM(tryHandleRAV(loc, msg, cmd, pmsg))) return *r;
        if (auto r = RM(tryHandleBrpResist(loc, msg, cmd, pmsg))) return *r;

        // All single-character rolls share one subject for checks, template reads, bars
        // and hidden results. Select it before the handler renders even nested templates.
        const auto proxyNote = proxied && !isRxCommand(cmd)
            ? i18n_.tr(loc, "dice.proxy_note", {{"agent", displayName(msg)}}) : std::string();
        if (proxied) context.select(pmsg);
        if (auto r = RM(playerRoll(loc, msg, pmsg, cmd, context.actor))) {
            if (!proxyNote.empty() && !r->empty()) *r = proxyNote + *r;
            return *r;
        }
        if (proxied) context.select(msg);
        if (auto r = tryHandlePersona(loc, msg, cmd))    return *r;  // .rpmode 人格切换
        if (auto r = tryHandleDnd(loc, msg, cmd))  return *r;  // .ss/.cast/.longrest/.ds (仅实际死亡豁免掷骰进入 roll)
        if (auto r = tryHandleGame(loc, msg, cmd))  return *r;  // .game 团务（须在 .ga 类之前独立匹配）
        if (auto r = tryHandleCoc7r(loc, msg, cmd, context)) return *r;
        if (auto r = tryHandleGen(loc, msg, cmd))   return *r;  // .coc / .dnd 车卡生成（不润色）
        if (auto r = tryHandleMaster(loc, msg, cmd))return *r;  // boton/botoff/blackqq/whitegroup… (须在 .bot 前)
        if (auto r = tryHandleBot(loc, msg, cmd))   return *r;  // .bot / .bot on/off (+账号定向)
        if (auto r = tryHandleSelfText(loc, msg, cmd)) return *r;  // .strSelfName/.strSelfCall (须在 .st 前)
        if (auto r = tryHandleLegacyStr(loc, msg, cmd)) return *r; // .strXXX → 统一 i18n 覆盖层
        if (auto r = tryHandleST(loc, msg, cmd))    return *r;  // .st 人物卡 (改自己的卡，不代骰)
        if (auto r = CAT("fun", tryHandleFavor(loc, msg, cmd))) return *r;  // .favor / 好感（好感度系统）
        if (auto r = CAT("fun", tryHandleJrrp(loc, msg, cmd)))  return *r;  // .jrrp 今日人品
        if (auto r = CAT("fun", tryHandleInsane(loc, msg, cmd)))return *r;  // .ti / .li 疯狂症状
        if (auto r = CAT("fun", tryHandleName(loc, msg, cmd)))  return *r;  // .name / .gn 随机名
        if (auto r = CAT("fun", tryHandleMe(loc, msg, cmd))) return *r;  // .me 第三人称动作
        if (auto r = CAT("fun", tryHandleAk(loc, msg, cmd))) return *r;  // .ak 抉择分歧
        if (auto r = CAT("fun", tryHandleNNN(loc, msg, cmd))) return *r; // .nnn 随机改名 (须在 .nn 前)
        if (auto r = tryHandleNN(loc, msg, cmd))    return *r;  // .nn 改名
        if (auto r = tryHandleSetcoc(loc, msg, cmd))return *r;  // .setcoc 房规 (须在 .set 前)
        if (auto r = tryHandleSetrav(loc, msg, cmd)) return *r;  // .setrav 对抗规则 (须在 .set 前)
        if (auto r = tryHandleSetww(loc, msg, cmd)) return *r;   // .setww 骰池默认值 (须在 .set 前)
        if (auto r = tryHandleMh(loc, msg, cmd)) return *r;      // .mh 神话淬炼
        if (auto r = tryHandlePlugin(loc, msg, cmd)) return *r;  // .plugin 分群插件启停
        if (auto r = tryHandleSystem(loc, msg, cmd)) return *r;  // .system info/stats (骰主)
        if (auto r = tryHandleSetsn(loc, msg, cmd)) return *r;  // .setsn 群名片模板 (须在 .set 前)
        if (auto r = tryHandleSetdnd(loc, msg, cmd))return *r;  // .setdnd DND模式开关 (须在 .set 前)
        if (auto r = tryHandleSet(loc, msg, cmd))   return *r;  // .set 默认骰
        if (auto r = CAT("fun", tryHandleSleep(loc, msg, cmd))) return *r;  // .sleep 休息
        if (auto r = CAT("deck", tryHandleDraw(loc, msg, cmd)))  return *r;  // .draw 抽牌堆
        if (auto r = CAT("deck", tryHandleDeck(loc, msg, cmd)))  return *r;  // .deck 牌堆列表
        if (auto r = CAT("deck", tryHandleGacha(loc, msg, cmd))) return *r;  // .gacha

        // Parse command and arguments
        auto [command, args] = splitCommand(cmd);
        std::string cmdLower = toLower(command);

        // 原版兼容（Shia 2026-07-11）：指令与参数之间的空格可省略——原版 DiceEvent
        // 是纯前缀匹配（".help指令"".ri+2"".trust3" 均合法）。首词精确匹配不到本段
        // 任何指令时，按「最长指令优先」回退拆分；交叉指令永远长者优先（.helpdoc >
        // .help、.alias > .ai），想让短指令吃字母参数须用空格隔开，与原版语义一致。
        {
            static const char* kWordCmds[] = {   // 本段全部词指令，按长度降序排列
                "helpdoc", "welcome", "dismiss", "ruleset", "replyre",
                "notice",
                "alias", "trust", "admin", "rules", "group", "reply", "cloud", "user", "bind", "info",
                // “game”不做免空格前缀回退——.game xx 由 tryHandleGame 直达（带空格），
                // 否则 .gameXXX 类 Lua 插件触发词会被拆成 game+XXX 吞掉。
                "buff", "send", "help", "text", "link", "init", "lang", "rule",
                "npc", "log", "hiy", "mod",
                "ai", "ob", "ri", "sn", "pc",
            };
            bool exact = false;   // 精确命中本段指令（如 ".rules"）→ 不做前缀回退，
            for (const char* w : kWordCmds)   // 否则会被更短的表项误拆（rules→rule+"s"）。
                if (cmdLower == w) { exact = true; break; }
            if (!exact) {
                for (const char* w : kWordCmds) {
                    size_t wl = std::char_traits<char>::length(w);
                    if (cmdLower.size() > wl && cmdLower.compare(0, wl, w) == 0) {
                        args = trim(cmd.substr(wl));
                        cmdLower = w;
                        break;
                    }
                }
            }
        }

        // ─── Core Commands ───────────────────────────────────
        if (cmdLower == "ai")      return handleAi(loc, args, msg);   // 本群 AI 开关
        if (cmdLower == "trust")   return handleTrust(loc, args, msg); // C：用户信任等级
        if (cmdLower == "admin")   return handleAdmin(loc, args, msg); // C：管理员授撤
        if (cmdLower == "user")    return handleLegacyUser(loc, args, msg);
        if (cmdLower == "cloud")   return handleLegacyCloud(loc, args, msg);
        if (cmdLower == "notice")  return handleNotice(loc, args, msg); // B：通知窗口注册
        if (cmdLower == "alias")   return handleAlias(loc, args, msg);  // SealDice-style command shortcuts
        if (cmdLower == "bind")    return handleIdentityBind(loc, args, msg);
        if (cmdLower == "info")    return handleIdentityInfo(loc, args, msg);
        if (cmdLower == "help")    return handleHelp(loc, args, msg);
        if (cmdLower == "helpdoc") return handleHelpDoc(loc, args, msg);
        if (cmdLower == "text")    return handleText(loc, args, msg);
        if (cmdLower == "hiy")     return handleHiy(loc, args, msg);
        if (cmdLower == "buff")    return handleBuff(loc, args, msg);
        if (isFeedbackWord(cmdLower)) return i18n_.tr(loc, "feedback.help"); // synthetic messages cannot submit
        if (cmdLower == "send")    return handleSend(loc, args, msg);
        if (cmdLower == "dismiss") return handleDismiss(loc, args, msg, false);
        if (cmdLower == "game")    return handleGame(loc, args, msg);
        if (cmdLower == "team")    return handleTeam(loc, args, msg, context);
        if (cmdLower == "log")     return handleLog(loc, args, msg);
        if (cmdLower == "group")   return handleGroup(loc, args, msg);
        if (cmdLower == "rules" || cmdLower == "rule") return handleRules(loc, args, msg);
        if (cmdLower == "ruleset") return handleRuleSet(loc, args, msg);
        if (cmdLower == "ob")      return handleObserve(loc, args, msg);
        if (cmdLower == "link")    return handleLink(loc, args, msg);   // 原版移植：跨窗口链接
        if (cmdLower == "ri")      return handleRi(loc, args, msg);
        if (cmdLower == "init")    return handleInit(loc, args, msg);
        if (cmdLower == "sn")      return handleSn(loc, args, msg);
        if (cmdLower == "welcome") return handleWelcome(loc, args, msg);
        if (cmdLower == "reply")   return handleReply(loc, args, msg);
        if (cmdLower == "replyre") return handleReplyEdit(loc, msg, args, true);
        if (cmdLower == "pc")      return handlePC(loc, args, msg, context);
        if (cmdLower == "npc")     return handleNpc(loc, args, msg, context);   // NPC 卡+代骰
        if (cmdLower == "mod")     return handleMod(loc, args, msg);
        if (cmdLower == "lang")    return handleLang(loc, args, msg);

        pluginFallbackEligible_ = true;
        if (shortcutDepth_ > 0) shortcutPluginBody_ = cmd;
        return "";
    }

private:
    // ─── Command Parsing ─────────────────────────────────────

    /// Strip a single leading prefix character. ASCII prefixes (. ! /) are one
    /// byte; full-width 。and ！are three UTF-8 bytes each.
    static std::string stripPrefix(const std::string& text) {
        if (text.empty()) return text;
        if (text[0] == '.' || text[0] == '!' || text[0] == '/') return text.substr(1);
        if (text.rfind("\xe3\x80\x82", 0) == 0 ||   // 。
            text.rfind("\xef\xbc\x81", 0) == 0)      // ！
            return text.substr(3);
        return text;
    }

    static std::pair<std::string, std::string> splitCommand(const std::string& raw) {
        auto pos = raw.find(' ');
        if (pos == std::string::npos) return {raw, ""};
        return {raw.substr(0, pos), trim(raw.substr(pos + 1))};
    }

    static std::string toLower(const std::string& s) {
        std::string r = s;
        for (auto& c : r) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return r;
    }

    /// 模糊查找：在 @p cands 里找匹配 @p q 的项。精确命中→只返回它；否则优先
    /// 前缀匹配，没有再退子串匹配（ASCII 大小写不敏感）。用于牌堆名 / help 主题。
    static std::vector<std::string> fuzzyFind(const std::string& q,
                                              const std::vector<std::string>& cands) {
        if (q.empty()) return {};
        std::string ql = toLower(q);
        std::vector<std::string> prefix, sub;
        for (const auto& c : cands) {
            std::string cl = toLower(c);
            if (cl == ql) return {c};                       // 精确
            if (cl.rfind(ql, 0) == 0) prefix.push_back(c);  // 前缀
            else if (cl.find(ql) != std::string::npos) sub.push_back(c);  // 子串
        }
        return !prefix.empty() ? prefix : sub;
    }

    static std::string trim(const std::string& s) {
        auto start = s.find_first_not_of(" \t\r\n");
        if (start == std::string::npos) return "";
        auto end = s.find_last_not_of(" \t\r\n");
        return s.substr(start, end - start + 1);
    }

    static int parseIntOr(const std::string& s, int fallback) {
        try { return std::stoi(s); } catch (...) { return fallback; }
    }

    // ─── Command Handlers ────────────────────────────────────

    std::string handleIdentityBind(Locale loc, const std::string& rawArgs, const Message& msg) {
        using identity::BindingStore;
        using identity::Kind;
        std::istringstream input(trim(rawArgs)); std::string first, arg, code, extra; input >> first >> arg >> code >> extra;
        if (!extra.empty()) return i18n_.tr(loc, "help.topic.bind");
        Kind kind = msg.type == MessageType::kPrivate ? Kind::User : Kind::Group;
        const std::string firstL = toLower(first);
        if (firstL == "qq" || firstL == "email" || firstL == "confirm") { kind = Kind::User; }
        else if (firstL == "qqgroup") { kind = Kind::Group; }
        else if (firstL != "discord" && firstL != "kook") { arg = first; }
        // 测试台等来源的 extra 可能是 null（非对象），value() 会抛 —— 统一安全读取。
        auto exval = [&msg](const char* k) {
            return msg.extra.is_object() ? msg.extra.value(k, std::string()) : std::string();
        };
        const std::string transport = exval("__identity_transport");
        auto& bindings = BindingStore::instance();
        if (firstL == "help") return i18n_.tr(loc, "help.topic.bind");
        if (kind == Kind::User && arg.starts_with("QQ:")) arg.erase(0, 3);
        if (kind == Kind::Group && (arg.starts_with("QQ-Group:") || arg.starts_with("QQGroup:")))
            arg = BindingStore::rawQQ(arg);

        // Discord/KOOK 用户互通：在 OneBot（真实 QQ）窗口执行，把该平台账号并入
        // 当前发送者的真实 QQ（虚拟数据合并，人物卡/好感即互通）。
        if (firstL == "discord" || firstL == "kook") {
            const std::string label = firstL == "discord" ? "Discord" : "KOOK";
            const std::string prefix = firstL == "discord" ? "DISCORD:" : "KOOK:";
            if (arg.starts_with(prefix)) arg.erase(0, prefix.size());
            if (arg.empty())
                return "用法：.bind " + firstL + " <" + label + " 用户ID>\n"
                    "在 OneBot（真实 QQ）窗口执行，把该 " + label + " 账号的数据并入你的 QQ。\n"
                    "对方需先在 " + label + " 上给机器人发过一条消息。";
            if (transport != "onebot_v11" && transport != "milky")
                return "请在 OneBot（真实 QQ）窗口执行 .bind " + firstL + "，以验证你的 QQ 身份。";
            if (!BindingStore::isRealQQ(msg.senderId)) return "当前会话没有有效的真实 QQ 号。";
            std::string error;
            if (!bindings.bindPlatformToQQ(db_, firstL, arg, msg.senderId, Kind::User, error))
                return "绑定失败：\n" + error;
            return "绑定成功。\n" + label + " 用户 " + arg + " 已关联到你的 QQ " + msg.senderId
                + "，人物卡、好感等数据互通。";
        }

        if (arg.empty() && firstL != "confirm") return i18n_.tr(loc, "help.topic.bind");

        const bool sourceOfficial = transport == "qq_official";
        const bool sourceOneBot = transport == "onebot_v11" || transport == "milky";
        const bool sourcePlatform = transport == "discord" || transport == "kook";
        if (!sourceOfficial && !sourceOneBot && !sourcePlatform)
            return "当前适配器不支持 QQ 身份绑定。";
        if (firstL == "confirm" && sourceOneBot) return i18n_.tr(loc, "help.topic.bind");

        if ((sourceOfficial || sourcePlatform) && kind == Kind::User &&
            (firstL == "confirm" || BindingStore::isRealQQ(arg))) {
            if (firstL != "qq" && firstL != "email" && firstL != "confirm") return i18n_.tr(loc, "help.topic.bind");
            if (msg.type != MessageType::kPrivate || msg.fromSelf) return i18n_.tr(loc, "identity_email.private_only");
            const std::string native = exval("__identity_native_sender");
            const std::string localUser = exval("__identity_local_sender");
            if (native.empty() || (sourceOfficial && localUser.empty())) return i18n_.tr(loc, "identity_email.no_identity");
            if (sourceOfficial ? !bindings.isKnownOfficial(db_, localUser, Kind::User)
                               : !bindings.isKnownPlatform(db_, transport, native, Kind::User))
                return i18n_.tr(loc, "identity_email.no_identity");
            const std::string context = json::array({transport, msg.adapterId, exval("official_bot_id"), native}).dump();
            std::unique_lock pendingLock(identityBindMutex_);
            const auto now = std::chrono::steady_clock::now();
            for (auto it = identityBindPending_.begin(); it != identityBindPending_.end();) {
                if (it->second.expires <= now) it = identityBindPending_.erase(it); else ++it;
            }
            auto pending = identityBindPending_.find(context);
            bool confirming = firstL == "confirm";
            bool forceEmail = firstL == "email" || toLower(code) == "email";
            if (confirming) {
                if (!code.empty()) return i18n_.tr(loc, "help.topic.bind");
                code = arg;
                if (pending == identityBindPending_.end()) return i18n_.tr(loc, "identity_email.missing");
                arg = pending->second.qq;
            } else if (!code.empty() && toLower(code) != "email") {
                // Compatibility with the previously documented confirmation syntax.
                confirming = true;
                if (pending == identityBindPending_.end() || pending->second.qq != arg)
                    return i18n_.tr(loc, "identity_email.missing");
            }
            if (!identity_email::validQQ(arg)) return i18n_.tr(loc, "identity_email.bad_qq");
            if (BindingStore::isRealQQ(msg.senderId)) return i18n_.tr(loc,
                msg.senderId == arg ? "identity_email.already_bound" : "identity_email.conflict");
            if (!confirming && pending == identityBindPending_.end() && identityBindPending_.size() >= 1000)
                return i18n_.tr(loc, "identity_email.busy");
            auto adapter = adapters_.getAdapter(msg.adapterId);
            if (!adapter || !adapter->isConnected()) return i18n_.tr(loc, "cloud_card.no_adapter");
            auto* translations = &i18n_;
            const bool oauth = confirming ? pending->second.oauth : !forceEmail && cloudCards_.hasClientKey(msg);
            if (oauth) {
                if (confirming && !code.empty()) return i18n_.tr(loc, "identity_email.oauth_confirm_usage");
                const bool queued = cloudCards_.dispatch(msg, confirming ? "confirm" : "auth",
                    [adapter, msg, loc, translations, arg](cloud_cards::Result res) {
                        if (!adapter->isConnected()) return;
                        if (res.key == "cloud_card.auth_code") res.key = "identity_email.oauth_auth_code";
                        auto text = translations->tr(loc, res.key, res.args);
                        if (res.key == "cloud_card.network" || res.key == "cloud_card.no_key" ||
                            res.key == "cloud_card.denied" || res.key == "cloud_card.expired" ||
                            res.key == "cloud_card.bad_response" || res.key == "identity_email.oauth_not_verified")
                            text += "\n" + translations->tr(loc, "identity_email.email_fallback", {{"qq", arg}});
                        adapter->sendReply(msg, text);
                    }, arg);
                if (queued && !confirming) {
                    identityEmail_.cancel(context);
                    identityBindPending_[context] = {arg, true, now + std::chrono::minutes(15)};
                }
                return i18n_.tr(loc, queued ? "identity_email.oauth_queued" : "cloud_card.busy", {{"qq", arg}});
            }
            const auto smtp = cfg_.get<json>("identity_email", json::object());
            if (!smtp.value("enabled", false)) return i18n_.tr(loc, "identity_email.disabled");
            if (confirming) {
                if (code.empty()) return i18n_.tr(loc, "identity_email.email_confirm_usage");
                const auto status = identityEmail_.verify(context, arg, code);
                if (status == identity_email::Status::Verified || status == identity_email::Status::Locked ||
                    status == identity_email::Status::Missing) identityBindPending_.erase(context);
                if (status != identity_email::Status::Verified)
                    return i18n_.tr(loc, "identity_email." + identity_email::statusKey(status));
                std::string error;
                const bool bound = sourceOfficial ? bindings.bindVerifiedOfficialToQQ(db_, localUser, arg, error)
                    : bindings.bindVerifiedPlatformToQQ(db_, transport, native, arg, error);
                if (!bound) return i18n_.tr(loc, "identity_email.bind_failed", {{"error", error}});
                return i18n_.tr(loc, "identity_email.success", {{"qq", arg}});
            }
            // Invalidate the identity-only OAuth session before switching; ordinary cloud access is independent.
            if (pending != identityBindPending_.end() && pending->second.oauth) {
                if (!cloudCards_.dispatch(msg, "logout", [](cloud_cards::Result) {}, pending->second.qq))
                    return i18n_.tr(loc, "cloud_card.busy");
                identityBindPending_.erase(pending);
            }
            const auto status = identityEmail_.begin(context, arg, smtp,
                [adapter, msg, loc, translations, arg](identity_email::Status result) {
                    if (adapter->isConnected()) adapter->sendReply(msg,
                        translations->tr(loc, "identity_email." + identity_email::statusKey(result), {{"qq", arg}}));
                });
            if (status == identity_email::Status::Queued)
                identityBindPending_[context] = {arg, false, now + std::chrono::minutes(15)};
            return i18n_.tr(loc, "identity_email." + identity_email::statusKey(status), {{"qq", arg}});
        }
        if (sourcePlatform) return i18n_.tr(loc, "help.topic.bind");
        const auto officialDirectBindHint = [&] { return i18n_.tr(loc, "help.topic.bind"); };

        // 群标识必须在待绑定的 OneBot 群内由群管理发起；私聊无法验证一个群的归属。
        if (kind == Kind::Group && msg.type != MessageType::kGroup)
            return "QQ群绑定必须在目标群内执行。";
        if (kind == Kind::Group && sourceOneBot && !senderIsGroupAdmin(msg))
            return "仅群主或群管理可以绑定本群的 QQ 官方标识。";

        const bool chooseUser = kind == Kind::User;
        const std::string local = exval(chooseUser ? "__identity_local_sender" : "__identity_local_target");
        const std::string current = chooseUser ? msg.senderId : msg.targetId;
        if (local.empty() && sourceOfficial) return "未取得当前官方身份，无法绑定。";

        if (BindingStore::isRealQQ(arg)) {
            if (!sourceOfficial)
                return "请在 OneBot 窗口填写官方标识进行反向绑定：\n.bind "
                    + std::string(kind == Kind::Group ? "qqgroup " : "qq ")
                    + "QQ-Official-机器人ID:OpenID";
            if (!cfg_.get<bool>("dice/allow_official_direct_bind", false))
                return officialDirectBindHint();
            std::string error;
            if (!bindings.bindOfficialToQQ(db_, local, arg, kind, error)) return "绑定失败：\n" + error;
            return std::string("绑定成功。\n当前官方") + (kind == Kind::Group ? "群" : "用户")
                + "已关联到真实 QQ " + arg + "。\n未连接 OneBot 时也会保留该真实 QQ 身份。";
        }

        if (!BindingStore::isOfficialId(arg))
            return "绑定目标格式不正确。\n真实 QQ 号只能是数字。\n官方标识应为 QQ-Official-机器人ID:OpenID。";
        if (!bindings.isKnownOfficial(db_, arg, kind))
            return "绑定失败：未发现这个官方" + std::string(kind == Kind::Group ? "群" : "用户")
                + "标识。\n请先让对应官方机器人在该群/私聊收到一条消息。\n不能空绑定 QQ-Official-xxx。";

        std::string error;
        if (sourceOneBot) {
            if (!BindingStore::isRealQQ(current)) return "当前 OneBot 会话没有有效的真实 QQ 号。";
            if (!bindings.bindOfficialToCurrentQQ(db_, arg, current, kind, error)) return "绑定失败：\n" + error;
            return "绑定成功。\n当前真实 QQ 会话已关联到：\n" + arg;
        }
        // 官方窗口中将一个 OpenID 关联到另一 OpenID 同样无法验证归属，不能作为默认通道。
        return officialDirectBindHint();
    }

    std::string handleIdentityInfo(Locale loc, const std::string& args, const Message& msg) {
        using identity::BindingStore; using identity::Kind;
        const std::string selector = toLower(trim(args));
        const Kind scope = selector == "qq" ? Kind::User : selector == "qqgroup" ? Kind::Group
            : (msg.type == MessageType::kPrivate ? Kind::User : Kind::Group);
        const std::string id = scope == Kind::User ? msg.senderId : msg.targetId;
        const std::string transport = msg.extra.is_object()
            ? msg.extra.value("__identity_transport", std::string()) : std::string();
        std::ostringstream out;
        out << "当前窗口信息\n";
        out << "类型：" << (scope == Kind::Group ? "群聊" : "私聊用户") << "\n";
        out << "规范标识：" << BindingStore::qualified(scope, id) << "\n";
        if (!transport.empty()) {
            const auto raw = msg.extra.value(scope == Kind::Group ? "__identity_native_target" : "__identity_native_sender", std::string());
            auto bot = msg.extra.value("official_bot_uin", std::string());
            if (bot.empty()) bot = msg.extra.value("official_bot_id", std::string());
            const identity::SealAddress source{transport, bot, msg.extra.value("guild_id", std::string()), msg.type == MessageType::kChannel};
            const auto address = source.id(raw, scope == Kind::Group);
            if (!address.empty() && address != BindingStore::qualified(scope, id)) out << "平台标识：" << address << "\n";
        }
        out << "业务号码：" << id << (BindingStore::isVirtual(id) ? "（Dice!Next 虚拟号，尚未绑定真实 QQ）" : "") << "\n";
        const auto endpoints = BindingStore::instance().endpoints(db_, id, scope);
        if (!endpoints.empty()) {
            out << "已绑定端点：\n";
            for (const auto& endpoint : endpoints) {
                if (endpoint.adapterType == "qq_official") {
                    out << "- QQ 官方机器人 " << endpoint.adapterAccount << "："
                        << BindingStore::officialId(endpoint.adapterAccount, endpoint.endpointId) << "\n";
                } else {
                    out << "- " << endpoint.adapterType << "（适配器 " << endpoint.adapterAccount
                        << "）：" << endpoint.endpointId << "\n";
                }
            }
        }
        if (transport == "qq_official") {
            const std::string bot = msg.extra.value("official_bot_id", std::string());
            const std::string raw = msg.extra.value(scope == Kind::Group ? "__identity_native_target" : "__identity_native_sender", std::string());
            const std::string official = BindingStore::officialId(bot, raw);
            out << "官方来源：QQ 官方机器人 / " << bot << " / " << raw << "\n";
            out << "官方标识：" << official << "\n";
            out << i18n_.tr(loc, scope == Kind::Group ? "identity_email.group_guide" : "identity_email.user_guide",
                {{"official", official}}) << "\n";
            out << "提示：群内用 .info qq 查看当前发言者的官方 OpenID。";
        } else {
            out << "来源适配器：" << (transport.empty() ? msg.platform : transport) << "\n";
            if (transport == "discord" || transport == "kook") out << i18n_.tr(loc, "identity_email.user_guide");
            else out << "反向绑定示例：\n.bind " << (scope == Kind::Group ? "qqgroup " : "qq ") << "QQ-Official-机器人ID:OpenID";
        }
        return out.str();
    }

    struct RoutedExpressionResult {
        bool ok = false;
        std::string detail;
        std::string error;
        std::string engine;
        std::vector<int> individualResults;
        std::string errorKey;
        long long value = 0;
        std::string matched, rest;   // DiceScript commands: the part that was run, and what follows it
        std::map<std::string, std::string> stored;   // $t variables a template assigned (DiceScript JSON)
        bool calculated = true;      // false: only text or a number, without dice or arithmetic
        bool unsupported = false;    // nothing was rolled; another engine may try
        std::optional<DiceResult> native;
    };

    /// Legacy .rs only exposes the final value.  Keep richer output for engines
    /// whose detail string has no conventional "=" boundary.
    static std::string shortRollDetail(const RoutedExpressionResult& result) {
        const size_t eq = result.detail.rfind('=');
        if (eq == std::string::npos) return result.detail;
        std::string tail = trim(result.detail.substr(eq + 1));
        return tail.empty() ? result.detail : tail;
    }

    static std::vector<std::string> normalizeExpressionOrder(const nlohmann::json& value) {
        static const std::array<std::string, 3> valid = {"dicenext", "onedice", "dicescript"};
        std::vector<std::string> order;
        if (value.is_array()) {
            for (const auto& item : value) {
                if (!item.is_string()) continue;
                const std::string id = item.get<std::string>();
                if (std::find(valid.begin(), valid.end(), id) == valid.end()) continue;
                if (std::find(order.begin(), order.end(), id) == order.end()) order.push_back(id);
            }
        }
        if (order.empty()) order.assign(valid.begin(), valid.end());
        return order;
    }

    nlohmann::json diceSettingsFor(const Message& msg) const {
        try {
            return scoped_settings::resolveSection(cfg_.getAll(), "dice", msg.platform, msg.adapterId);
        } catch (...) { return nlohmann::json::object(); }
    }

public:
    bool listenAtWhenOff(const Message& msg) const {
        return diceSettingsFor(msg).value("listen_at_when_off", true);
    }
private:

    std::vector<std::string> expressionOrder(const Message& msg) const {
        const nlohmann::json diceSettings = diceSettingsFor(msg);
        const std::string mode = diceSettings.value("expression_mode", std::string("enhanced"));
        if (mode == "original") return {"dicenext"};
        if (mode == "compatible") return {"dicenext", "onedice"};
        if (mode == "custom")
            return normalizeExpressionOrder(diceSettings.value("expression_order", nlohmann::json::array()));
        return {"dicenext", "onedice", "dicescript"};
    }

    struct DiceScriptHostState {
        CommandRouter* router = nullptr;
        const Message* message = nullptr;
        std::unordered_map<std::string, std::string> values;
        std::unordered_set<std::string> missing;
        bool missingIsZero = false;
        bool useBindings = false;     // 名称绑定过式子（.st &手枪=1d10+2）时取式子
        std::map<std::string, std::string> stored;
    };

    // $t 开头的变量：每人每群一份，只保留到重启。
    std::map<std::string, std::string> scriptVars_;
    std::mutex scriptVarsMutex_;
    static std::string scriptVarKey(const Message& msg, const std::string& name) {
        return msg.adapterId + "\n" + cardScope(msg) + "\n" + msg.senderId + "\n" + name;
    }
    static int diceScriptStore(void* userdata, const char* name, const char* value) {
        auto* state = static_cast<DiceScriptHostState*>(userdata);
        if (state == nullptr || state->router == nullptr || name == nullptr || value == nullptr) return 0;
        try {
            state->values[name] = value;
            if (std::string_view(name).starts_with("$t") && std::string_view(value).size() <= 4096) {
                auto& router = *state->router;
                std::lock_guard<std::mutex> lock(router.scriptVarsMutex_);
                if (router.scriptVars_.size() >= 20000) router.scriptVars_.clear();
                router.scriptVars_[scriptVarKey(*state->message, name)] = value;
                state->stored[name] = value;
            } else if (const auto key = scriptStoreKey(*state->message, name); !key.empty() && state->router->scriptVarSet_) {
                const auto parsed = json::parse(value, nullptr, false);
                if (parsed.is_object() && parsed.contains("v") && (parsed["v"].is_string() || parsed["v"].is_number()))
                    state->router->scriptVarSet_(key, parsed["v"].is_string() ? parsed["v"].get<std::string>() : parsed["v"].dump());
            }
            return 1;
        } catch (...) { return 0; }
    }

    static uint64_t diceScriptRandom(void* failure, uint64_t upperBound) {
        if (upperBound <= 1) return 0;
        // Never unwind through the C ABI. word() itself falls back instead of throwing;
        // this guard only protects against unexpected exceptions.
        try { return secure_random::below(upperBound); }
        catch (...) { if (failure) *static_cast<bool*>(failure) = true; return 0; }
    }

    static size_t diceScriptLoad(void* userdata, const char* name,
                                 char* buffer, size_t capacity) {
        auto* state = static_cast<DiceScriptHostState*>(userdata);
        if (state == nullptr || state->router == nullptr ||
            state->message == nullptr || name == nullptr || *name == '\0')
            return 0;
        const std::string key(name);
        auto it = state->values.find(key);
        if (it == state->values.end()) {
            if (state->missing.count(key) != 0) return 0;
            std::string stored;
            if (key.starts_with("$t")) {
                std::lock_guard<std::mutex> lock(state->router->scriptVarsMutex_);
                const auto found = state->router->scriptVars_.find(scriptVarKey(*state->message, key));
                if (found != state->router->scriptVars_.end()) stored = found->second;
            } else if (const auto storeKey = scriptStoreKey(*state->message, key); !storeKey.empty()) {
                if (state->router->scriptVarGet_)
                    if (const auto saved = state->router->scriptVarGet_(storeKey)) stored = scriptValue(*saved);
            } else if (const std::string bound = state->useBindings ? state->router->boundExpression(*state->message, key) : "";
                       !bound.empty()) {
                stored = json{{"t", 5}, {"v", {{"expr", bound}}}}.dump();   // .st &手枪=1d10+2
            } else {
                auto value = state->router->aiGetAttr(*state->message, key);
                for (const auto& [prefix, divisor] : {std::pair<std::string, int>{"困难", 2}, {"极难", 5}})
                    if (!value && key.size() > prefix.size() && key.starts_with(prefix))
                        if (auto base = state->router->aiGetAttr(*state->message, key.substr(prefix.size())))
                            value = *base / divisor;
                if (value) stored = "{\"t\":0,\"v\":" + std::to_string(*value) + "}";
            }
            // DiceScript 自带的函数名不是人物卡上的名称。
            static const std::set<std::string> functions{"floor", "ceil", "round", "abs", "int", "toInt", "float", "toFloat", "bool",
                "toBool", "str", "toStr", "repr", "typeId", "load", "loadRaw", "store", "loadRawAttr", "loadRawItem", "dir"};
            if (stored.empty() && state->missingIsZero && !functions.count(key)) stored = "{\"t\":0,\"v\":0}";
            if (stored.empty()) {
                state->missing.insert(key);
                return 0;
            }
            it = state->values.emplace(key, std::move(stored)).first;
        }
        const size_t required = it->second.size() + 1;
        if (buffer != nullptr && capacity >= required)
            std::memcpy(buffer, it->second.c_str(), required);
        return required;
    }

    /// 省略面数时用个人或本群的默认骰；奖励骰、惩罚骰的名称用当前语言。
    DiceExpressionOptions rollOptions(const Message& msg) const {
        DiceExpressionOptions options;
        std::string faces = personalDefaultDice(msg);
        if (faces.empty()) faces = getGroupSetting(msg, "groupDefaultDice");
        if (const int value = parseIntOr(faces, 0); value > 0) options.defaultFaces = value;
        const Locale loc = resolver_.resolve(msg);
        options.bonusLabel = i18n_.tr(loc, "dice.bp.bonus");
        options.penaltyLabel = i18n_.tr(loc, "dice.bp.penalty");
        return options;
    }

    enum class ScriptRun {
        kExpression,   // 整段必须是算式，名称须在人物卡上
        kCommand,      // 取开头能执行的部分，其余是原因；没有录入的名称算 0
        kText,         // {…} 模板：允许赋值和多条语句，结果可以是文字
        kFormat,       // 整段文字是一个模板，其中的 {…} 与 {% … %} 共用变量
    };
    RoutedExpressionResult runDiceScript(const Message& msg, const std::string& text, int faces, ScriptRun mode,
                                         const std::map<std::string, std::string>* temps = nullptr) {
        RoutedExpressionResult out;
        out.engine = "dicescript";
        dicescript_runtime_options options{};
        dicescript_default_runtime_options(&options);
        options.dice.default_faces = faces;
        options.dice.random = diceScriptRandom;
        bool randomFailed = false;
        options.dice.random_userdata = &randomFailed;
        options.enable_default_dice = 1;
        std::snprintf(options.default_dice_side_expression,
                      sizeof(options.default_dice_side_expression), "%d", faces);
        options.enable_dice_coc = options.enable_dice_fate = 1;
        options.enable_dice_wod = options.enable_dice_double_cross = 1;
        options.disable_blocks = mode == ScriptRun::kCommand;
        std::unique_ptr<dicescript_context, decltype(&dicescript_context_destroy)> context(
            dicescript_context_create(&options), &dicescript_context_destroy);
        if (!context) { out.error = "failed to create DiceScript context"; return out; }
        DiceScriptHostState hostState{this, &msg};
        hostState.missingIsZero = mode != ScriptRun::kExpression;
        hostState.useBindings = mode != ScriptRun::kExpression;
        if (temps) hostState.values.insert(temps->begin(), temps->end());
        dicescript_host_callbacks host{};
        host.load = diceScriptLoad;
        host.store = diceScriptStore;
        host.userdata = &hostState;
        dicescript_context_set_host_callbacks(context.get(), &host);

        auto result = std::make_unique<dicescript_script_result>();
        if (mode == ScriptRun::kExpression
            && !dicescript_context_validate_expression(context.get(), text.c_str(), result.get())) {
            out.unsupported = result->error_kind == DICESCRIPT_ERROR_UNSUPPORTED_SYNTAX;
            out.error = result->error;
            return out;
        }
        *result = {};
        const int ran = mode == ScriptRun::kExpression ? dicescript_context_eval(context.get(), text.c_str(), result.get())
            : mode == ScriptRun::kCommand ? dicescript_context_run_prefix(context.get(), text.c_str(), result.get())
            : mode == ScriptRun::kFormat ? dicescript_context_format(context.get(), text.c_str(), result.get())
            : dicescript_context_run_complete(context.get(), text.c_str(), result.get());
        if (randomFailed) { out.error = "Secure random source unavailable"; return out; }
        if (!ran) {
            out.unsupported = result->error_kind == DICESCRIPT_ERROR_UNSUPPORTED_SYNTAX;
            out.error = result->error;
            return out;
        }
        const bool numeric = roll_command::isNumericResult(result->type);
        if (!numeric && mode == ScriptRun::kExpression) {
            out.error = "expression result is not numeric";
            out.errorKey = "dice.error.non_numeric";
            return out;
        }
        out.ok = true;
        out.value = result->type == DICESCRIPT_VALUE_FLOAT ? static_cast<long long>(result->number)
            : result->type == DICESCRIPT_VALUE_INT ? static_cast<long long>(result->integer) : 0;
        out.calculated = result->has_calculation != 0 || result->sample_count != 0;
        const size_t consumed = mode == ScriptRun::kCommand ? (std::min)(result->consumed_bytes, text.size()) : text.size();
        out.matched = trim(text.substr(0, consumed));
        out.rest = text.substr(consumed);
        out.individualResults.assign(result->samples, result->samples + result->sample_count);
        out.stored = std::move(hostState.stored);
        out.detail = mode == ScriptRun::kText || mode == ScriptRun::kFormat ? std::string(result->text)
            : roll_command::renderScriptDetail(out.matched, result->text, result->detail);
        return out;
    }

    /// 算式里的人物卡名称换成数值（负数加括号）。没有名称或有名称查不到时返回空。
    std::optional<std::string> substituteNames(const Message& msg, const std::string& expr) {
        std::string out;
        bool named = false;
        for (size_t i = 0; i < expr.size();) {
            size_t stop = i;
            while (command_spacing::nonAscii(expr, stop)) ++stop;
            if (stop == i) { out += expr[i++]; continue; }
            const std::string name = expr.substr(i, stop - i);
            if (name == "优势" || name == "劣势" || name == "優勢" || name == "劣勢") out += name;
            else if (auto value = aiGetAttr(msg, name)) {
                out += *value < 0 ? "(" + std::to_string(*value) + ")" : std::to_string(*value);
                named = true;
            } else return std::nullopt;
            i = stop;
        }
        return named ? std::optional<std::string>(out) : std::nullopt;
    }

    /// 按设置里的引擎顺序求值：前一个引擎认不出写法时才交给下一个。
    /// @p faces 是省略面数时的面数，0 = 个人或本群的默认骰。
    RoutedExpressionResult evaluateExpression(const Message& msg, const std::string& expr, int faces = 0) {
        RoutedExpressionResult last;
        last.error = "unsupported expression";
        last.unsupported = true;
        DiceExpressionOptions options = rollOptions(msg);
        if (faces > 0) options.defaultFaces = faces;
        const auto order = expressionOrder(msg);
        for (const std::string& id : order) {
            if (id == "dicenext") {
                // 后面还有引擎时把带名称的算式留给它们，过程里会写出名称。
                const auto named = order.size() == 1 ? substituteNames(msg, expr) : std::nullopt;
                auto result = engine_.roll(named.value_or(expr), options);
                RoutedExpressionResult out;
                out.ok = result.ok();
                out.engine = id;
                out.unsupported = !out.ok && result.failureKind != DiceFailureKind::kEvaluation;
                if (out.ok) {
                    out.detail = result.formattedOutput;
                    out.individualResults = result.individualResults;
                    out.value = result.modifiedTotal;
                } else out.error = result.error;
                out.native = std::move(result);
                if (!out.unsupported) return out;
                last = std::move(out);
            } else if (id == "onedice") {
                // `1d20>10?1:0` 是 DiceScript 的条件写法；OneDice 的 `?` 含义不同，仅在它排在最前时使用。
                if (order.front() != id && expr.find('?') != std::string::npos
                    && std::find(order.begin(), order.end(), "dicescript") != order.end()) continue;
                auto result = onedice::eval(roll_command::oneDiceAdvantage(substituteNames(msg, expr).value_or(expr),
                    options.defaultFaces), options.defaultFaces, secure_random::die);
                RoutedExpressionResult out;
                out.ok = result.ok;
                out.engine = id;
                out.unsupported = !result.ok && result.errorKind == onedice::ErrorKind::UnsupportedSyntax;
                out.detail = result.detail;
                out.error = result.error;
                out.value = result.value;
                if (!out.unsupported) return out;
                last = std::move(out);
            } else {
                auto out = runDiceScript(msg, expr, options.defaultFaces, ScriptRun::kExpression);
                if (!out.unsupported) return out;
                last = std::move(out);
            }
        }
        return last;
    }

    /// `.st` 的数值：按加减号分段求值，每段取整后依次相加；@p negative 表示第一段前是减号。
    std::optional<int> cardChange(const Message& msg, const std::string& text, bool negative) {
        long long total = 0;
        int depth = 0;
        size_t begin = 0;
        char before = '+';   // 段首的正负号属于数值本身
        for (size_t i = 0; i <= text.size(); ++i) {
            const char c = i < text.size() ? text[i] : '\0';
            if (c == '(') ++depth;
            else if (c == ')') --depth;
            const bool split = depth == 0 && (c == '+' || c == '-') && std::string("+-*/%^,").find(before) == std::string::npos;
            if (c != ' ' && c != '\0') before = c;
            if (!split && i < text.size()) continue;
            const std::string part = trim(text.substr(begin, i - begin));
            auto value = arith::evaluate(part, [&](const std::string& name) { return aiGetAttr(msg, name); }, arithRoller()).value;
            if (!value)   // 2d6k1 等写法由所选的表达式引擎计算
                if (const auto rolled = rollFor(msg, part); rolled.ok()) value = rolled.modifiedTotal;
            if (!value) return std::nullopt;
            total += negative ? -static_cast<long long>(*value) : *value;
            negative = c == '-';
            begin = i + 1;
        }
        if (total < (std::numeric_limits<int>::min)() || total > (std::numeric_limits<int>::max)()) return std::nullopt;
        return static_cast<int>(total);
    }

    /// 各指令共用的求值入口：结果是整数，写法跟随所选的表达式引擎。
    DiceResult rollFor(const Message& msg, const std::string& expr, int faces = 0) {
        auto result = evaluateExpression(msg, expr, faces);
        if (result.native) return *result.native;
        if (!result.ok) return DiceResult::failure(expr, result.error, 2001,
            result.unsupported ? DiceFailureKind::kUnsupportedSyntax : DiceFailureKind::kEvaluation);
        if (result.value < (std::numeric_limits<int>::min)() || result.value > (std::numeric_limits<int>::max)())
            return DiceResult::failure(expr, "result is out of range", 2001, DiceFailureKind::kEvaluation);
        return DiceResult::success(expr, {}, static_cast<int>(result.value), result.detail, result.detail);
    }

    /// 引擎给出的英文错误换成当前语言的说明。
    std::string rollErrorText(Locale loc, const std::string& error) const {
        const std::string text = toLower(error);
        const auto has = [&](const char* part) { return text.find(part) != std::string::npos; };
        const char* key = "syntax";
        if (has("division by zero")) key = "divide_zero";
        else if (has("too many dice") || has("more than") || has("out of range") || has("too large")
                 || has("limit") || has("overflow") || has("outside 1..")) key = has("faces are outside") ? "faces" : has("count is outside") ? "count" : "limit";
        else if (has("dice count")) key = "count";
        else if (has("faces must") || has("sides must")) key = "faces";
        else if (has("random source")) key = "random";
        return i18n_.tr(loc, std::string("dice.error.why.") + key);
    }
    std::string rollError(Locale loc, const std::string& error) const {
        return i18n_.tr(loc, "dice.error.roll", {{"error", rollErrorText(loc, error)}});
    }

    /// Detect & handle a roll command (".r", ".rh", ".rs", ".r3d6", ".r3d6 攻击").
    /// Returns nullopt if `cmd` is not a roll command (so other handlers run).
    std::optional<std::string> tryHandleRoll(Locale loc, const Message& msg,
                                             const std::string& cmd, const Message& origin) {
        if (cmd.empty()) return std::nullopt;
        const bool legacyHidden = cmd[0] == 'h' || cmd[0] == 'H';
        if (!legacyHidden && cmd[0] != 'r' && cmd[0] != 'R') return std::nullopt;
        // `.rf [原因]`：青果骰的命运骰，OneDice 排在最前时可用。
        if (const std::string head = toLower(cmd.substr(0, cmd.find(' '))); head == "rf" && expressionOrder(msg).front() == "onedice") {
            if (!groupFeatureEnabled(msg, "roll")) return std::string();
            return handleRoll(loc, msg, "4df " + trim(cmd.substr(2)));
        }

        // Parse flags after 'r': 's' (short) and 'h' (hidden), in any order.
        size_t j = 1;
        bool hidden = legacyHidden;
        bool shortForm = false;
        while (j < cmd.size()) {
            char cj = static_cast<char>(std::tolower(static_cast<unsigned char>(cmd[j])));
            if (cj == 's') { shortForm = true; ++j; }
            else if (cj == 'h') { hidden = true; ++j; }
            else break;
        }
        // What follows the flags must look like a roll; otherwise this is some
        // other command that merely starts with 'r' (reply, ra, rc, ...).
        // `.r侦查` 与 `.r 侦查` 相同：后面可以直接跟中文。
        const bool gluedText = !legacyHidden && command_spacing::nonAscii(cmd, j);
        if (j < cmd.size() && !gluedText) {
            char cj = cmd[j];
            bool ok = (cj == ' ' || std::isdigit(static_cast<unsigned char>(cj)) ||
                       cj == 'd' || cj == 'D' || cj == '(' ||
                       cj == '+' || cj == '-' || cj == '#');
            if (!ok) return std::nullopt;
        }

        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        const bool compact = j < cmd.size() && !gluedText &&
            !std::isspace(static_cast<unsigned char>(cmd[j]));
        std::string out = handleRoll(loc, msg, trim(cmd.substr(j)), shortForm, compact);
        if (hidden) { s_cmdInfo = nullptr; sendPrivate(origin, out, msg); return i18n_.tr(loc, "dice.roll.hidden", {{"nick", displayName(msg)}}); }
        return out;
    }

    /// .r 的 commandInfo 项（海豹 cmd=roll：expr/reason/result）。result 是整数就存数字，
    /// 否则（命运骰、骰池等）原样存文本。
    void noteRollInfo(const Message& msg, const std::string& expr, const std::string& reason,
                      const std::string& resultText) {
        nlohmann::json item{{"expr", expr}};
        if (!reason.empty()) item["reason"] = reason;
        const std::string r = trim(resultText);
        const size_t digits = !r.empty() && r[0] == '-' ? 1 : 0;
        if (r.size() > digits && r.size() < 10
            && r.find_first_not_of("0123456789", digits) == std::string::npos)
            item["result"] = parseIntOr(r, 0);
        else
            item["result"] = r;
        addCommandInfoItem("roll", "", displayNameRaw(msg), std::move(item));
    }

    struct AttributeExpression {
        std::string expression;   // 代入数值后的算式
        std::string source;       // 玩家写的算式（不含 N#）
        std::string reason;
    };

    /// 带骰子的算式里的人物卡属性：`1d手枪`、`手枪+1d10`。算式须紧挨着写，且每个名称都在
    /// 人物卡上有数值；没有骰子或含有其它写法时返回空，按原来的流程处理。
    std::optional<AttributeExpression> attributeExpression(const Message& msg, const std::string& text) {
        const size_t end = std::min(text.find_first_of(" \t\r\n"), text.size());
        const auto digit = [&](size_t at) { return at < end && std::isdigit(static_cast<unsigned char>(text[at])); };
        size_t begin = 0;
        while (digit(begin)) ++begin;
        begin = begin > 0 && begin < end && text[begin] == '#' ? begin + 1 : 0;
        std::string out = text.substr(0, begin);
        bool operand = true, dice = false, named = false;
        for (size_t i = begin; i < end;) {
            const char ch = text[i];
            if (digit(i)) {
                if (!operand) return std::nullopt;
                while (digit(i)) out += text[i++];
                operand = false;
            } else if (command_spacing::nonAscii(text, i)) {
                size_t stop = i;
                while (stop < end && command_spacing::nonAscii(text, stop)) ++stop;
                const auto value = operand ? aiGetAttr(msg, text.substr(i, stop - i)) : std::nullopt;
                if (!value) return std::nullopt;
                out += *value < 0 ? "(" + std::to_string(*value) + ")" : std::to_string(*value);
                named = true; operand = false; i = stop;
            } else if (ch == 'd' || ch == 'D') {
                if (i == begin) return std::nullopt;   // `.rd测试` 是默认骰加原因
                out += ch; ++i; dice = true;
                operand = i < end && (digit(i) || text[i] == '(' || command_spacing::nonAscii(text, i));
            } else if (ch == '(' || ch == ')') {
                if (operand != (ch == '(')) return std::nullopt;
                out += ch; ++i;
            } else if (ch == '+' || ch == '-' || ch == '*' || ch == '/') {
                if (operand) return std::nullopt;
                out += ch; ++i; operand = true;
            } else return std::nullopt;
        }
        if (operand || !dice || !named) return std::nullopt;
        return AttributeExpression{out, text.substr(begin, end - begin), trim(text.substr(end))};
    }

    static bool containsText(const std::string& expr) {
        return std::any_of(expr.begin(), expr.end(), [](unsigned char ch) { return ch >= 0x80; });
    }
    static bool containsLetter(const std::string& expr) {
        return std::any_of(expr.begin(), expr.end(), [](unsigned char ch) { return ch < 0x80 && std::isalpha(ch); });
    }
    /// 算式里有人物卡上没有的名称。「优势」「劣势」是骰子修饰，不是名称。
    bool attributeMissing(const Message& msg, const std::string& expr) {
        for (size_t i = 0; i < expr.size();) {
            size_t stop = i;
            while (command_spacing::nonAscii(expr, stop)) ++stop;
            const std::string name = expr.substr(i, stop - i);
            if (name == "优势" || name == "劣势") return false;
            if (!name.empty() && !aiGetAttr(msg, name)) return true;
            i = stop + 1;
        }
        return false;
    }

    /// `.st &手枪=1d6` 存下的算式；没有时返回空。
    std::string boundExpression(const Message& msg, const std::string& name) {
        if (name.empty()) return {};
        std::string expr = getUserSetting(msg, "wpn:" + name);
        if (expr.empty()) {
            auto expressions = cards_.getExpressionsByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)));
            if (auto it = expressions.find(CharacterCardStore::canonical(name)); it != expressions.end()) expr = it->second;
        }
        return expr;
    }

    /// 原版 COC7 人物卡自带的伤害式；没有伤害加值时去掉这一项。
    std::string builtinExpression(const Message& msg, const std::string& name) const {
        if (dndModeOn(msg)) return {};
        const auto it = coc7Expressions().find(toLower(name));
        if (it == coc7Expressions().end()) return {};
        std::string expr = it->second;
        const size_t at = expr.find("+db");
        if (at == std::string::npos) return expr;
        const std::string bonus = effectiveDamageBonus(msg);
        return bonus.empty() || bonus == "0" ? expr.substr(0, at) : expr.replace(at + 1, 2, "(" + bonus + ")");
    }

    std::string rollReply(Locale loc, const Message& msg, const std::string& reason, const std::vector<std::string>& results) {
        I18n::Args args{{"nick", displayName(msg)}, {"reason", reason}, {"res", results.front()}};
        if (results.size() == 1)
            return i18n_.tr(loc, reason.empty() ? "dice.roll.result" : "dice.roll.result_reason", args);
        for (size_t i = 0; i < results.size(); ++i) args["res"] = (i ? args["res"] + ", " : "") + "\n" + results[i];
        args["turn"] = std::to_string(results.size());
        return i18n_.tr(loc, reason.empty() ? "dice.roll.multi" : "dice.roll.multi_reason", args);
    }

    // 轮盘骰——GM 用 .game rou N 启用后，本群纯 1dN/dN 掷骰改为袋中
    // 不放回抽取（防「重骰刷点」，原版 DiceRoulette）。仅拦单骰、单轮。
    std::optional<std::string> rouletteReply(Locale loc, const Message& msg, const std::string& expr, const std::string& reason) {
        if (msg.type != MessageType::kGroup) return std::nullopt;
        std::string le = toLower(expr);
        if (le.rfind("1d", 0) == 0) le = le.substr(1);
        if (le.size() < 2 || le[0] != 'd' || le.find_first_not_of("0123456789", 1) != std::string::npos) return std::nullopt;
        const int face = parseIntOr(le.substr(1), 0);
        const auto drawn = face > 0 ? rouletteDraw(msg, face) : std::nullopt;
        if (!drawn) return std::nullopt;
        recordDiceSamples(msg, face, {*drawn});
        noteRollInfo(msg, "1D" + std::to_string(face), reason, std::to_string(*drawn));
        return rollReply(loc, msg, reason, {"1D" + std::to_string(face) + "=" + std::to_string(*drawn)});
    }

    enum class RollView { kFull, kShort, kRounds };

    /// OneDice 或 DiceScript 排在最前时，算式与原因按该引擎自己的规则划分（青果骰、海豹的做法）。
    /// 返回空：由通用流程处理（最前的引擎认不出，而后面还有别的引擎）。
    /// @p fallback 是只写了原因时掷的算式，空 = 默认骰。
    std::optional<std::string> rollByLeadEngine(Locale loc, const Message& msg, std::string text, bool compact,
                                                RollView view, const std::string& fallback = {}) {
        const auto order = expressionOrder(msg);
        if (order.front() == "dicenext") return std::nullopt;
        const bool script = order.front() == "dicescript", only = order.size() == 1;
        const bool reasonsOff = cfg_.get<bool>("dice/roll_reason_disabled", false);
        const int faces = rollOptions(msg).defaultFaces;
        const std::string defaultDie = fallback.empty() ? "D" + std::to_string(faces) : fallback;

        int turns = 1;
        size_t digits = 0;
        while (digits < text.size() && std::isdigit(static_cast<unsigned char>(text[digits]))) ++digits;
        if (digits > 0 && digits < text.size() && text[digits] == '#') {
            turns = parseIntOr(text.substr(0, digits), 11);
            text = trim(text.substr(digits + 1));
            compact = true;
            if (turns > 10) return i18n_.tr(loc, "dice.roll.too_many", {{"max", "10"}, {"n", std::to_string(turns)}});
            if (turns < 1 && !script) return i18n_.tr(loc, "dice.roll.too_few");
            turns = (std::max)(turns, 1);
        }

        if (!script && turns > 1 && view == RollView::kRounds) view = RollView::kShort;   // 青果骰连掷骰池时只列结果

        std::string expr = text, reason, shown;
        if (const std::string bound = boundExpression(msg, text); !bound.empty()) {
            expr = bound; reason = text;
        } else if (text.empty()) {
            auto preset = cards_.getValueByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)), "__DefaultDiceExp");
            expr = fallback.empty() && preset && preset->is_string() ? preset->get<std::string>() : defaultDie;
        } else if (compact && (text[0] == '+' || text[0] == '-') && text.find_first_of("dD") == std::string::npos
                   && text.size() > 1 && std::isdigit(static_cast<unsigned char>(text[1]))) {
            expr = defaultDie + text;            // .r-5 / .r+5：默认骰 ± 修正
        } else if (compact && (roll_command::isBareDieWithWord(text)
                   || (script && std::tolower(static_cast<unsigned char>(text[0])) == 'd' && command_spacing::nonAscii(text, 1)
                       && text.compare(1, 6, "优势") != 0 && text.compare(1, 6, "劣势") != 0))) {
            expr = defaultDie; reason = text.substr(1);   // .rd测试
        } else if (!script) {
            // 数字、运算符和人物卡上的名称组成算式，遇到别的内容为止；名称代入数值。
            const std::string source = roll_command::oneDiceAdvantage(text, faces);
            size_t at = 0;
            expr.clear();
            while (at < source.size()) {
                if (const size_t run = onedice::prefixLength(source.substr(at))) {
                    expr += source.substr(at, run); shown += source.substr(at, run); at += run;
                    continue;
                }
                size_t stop = at;
                while (command_spacing::nonAscii(source, stop)) ++stop;
                std::optional<int> value;
                for (; stop > at && !(value = aiGetAttr(msg, source.substr(at, stop - at))); )
                    do --stop; while (stop > at && (static_cast<unsigned char>(source[stop]) & 0xc0u) == 0x80u);
                if (!value) break;
                expr += "(" + std::to_string(*value) + ")";
                shown += source.substr(at, stop - at) + "(" + std::to_string(*value) + ")";
                at = stop;
            }
            reason = trim(source.substr(at));
            if (expr.empty()) { expr = defaultDie; reason = text; }
        }

        std::vector<std::string> results;
        for (int turn = 0; turn < turns; ++turn) {
            RoutedExpressionResult result;
            std::string res;
            const auto whole = [&] {
                expr = defaultDie; shown.clear(); reason = text;
            };
            if (script) {
                result = runDiceScript(msg, expr, faces, ScriptRun::kCommand);
                if (!result.ok || !result.calculated) {
                    if (!result.ok && !only) return std::nullopt;
                    if (expr == defaultDie) return rollError(loc, result.error);
                    whole();
                    result = runDiceScript(msg, expr, faces, ScriptRun::kCommand);
                    if (!result.ok) return rollError(loc, result.error);
                } else if (expr == text) {
                    const std::string rest = trim(result.rest);
                    if (!only && !rest.empty() && result.rest[0] > ' ') return std::nullopt;
                    reason = rest;
                }
                res = result.detail;
            } else {
                auto rolled = onedice::eval(expr, faces, secure_random::die);
                if (!rolled.ok && rolled.errorKind == onedice::ErrorKind::UnsupportedSyntax && expr != defaultDie) {
                    if (!only) return std::nullopt;
                    // 「attack」这样的单词不是算式。
                    if (expr.find_first_of("0123456789") == std::string::npos && std::isalpha(static_cast<unsigned char>(expr[0]))) {
                        whole();
                        rolled = onedice::eval(expr, faces, secure_random::die);
                    }
                }
                if (!rolled.ok) return rollError(loc, rolled.error);
                result.ok = true;
                result.value = rolled.value;
                result.matched = shown.empty() || shown == expr ? rolled.expression : shown;
                const std::string head = result.matched + "=";
                res = view == RollView::kRounds
                    ? head + rolled.rounds + "=" + (rolled.brief != rolled.rounds ? rolled.brief + "=" : "") + rolled.result
                    : result.matched + rolled.detail.substr((std::min)(rolled.expression.size(), rolled.detail.size()));
                result.detail = head + rolled.result;
            }
            if (reasonsOff) reason.clear();
            if (turns == 1) if (auto drawn = rouletteReply(loc, msg, result.matched, reason)) return drawn;
            if (!result.individualResults.empty()) recordSimpleDiceResult(msg, result.matched, result.individualResults);
            noteRollInfo(msg, result.matched, reason, shortRollDetail(result));
            results.push_back(view == RollView::kShort ? shortRollDetail(result) : res);
        }
        return rollReply(loc, msg, reason, results);
    }

    std::string handleRoll(Locale loc, const Message& msg, const std::string& restRaw,
                           bool shortForm = false, bool compact = false) {
        std::string rest = substituteFormulaAttrs(restRaw, msg);   // 展开 +db 等公式属性
        if (auto reply = rollByLeadEngine(loc, msg, rest, compact, shortForm ? RollView::kShort : RollView::kFull))
            return *reply;
        const bool nativeOnly = expressionOrder(msg) == std::vector<std::string>{"dicenext"};
        // `1d20优势` 与 `d20优势` 相同。
        static const std::regex oneDieAdvantage("^(\\d+#)?1([dD]\\d*(优势|劣势|優勢|劣勢))");
        if (!nativeOnly) rest = std::regex_replace(rest, oneDieAdvantage, "$1$2");
        // Split before selecting an expression engine. In particular, `.rd测试`
        // is the historic compact spelling for default die + reason, not a
        // Unicode DiceScript identifier.
        auto parsedRoll = nativeOnly ? roll_command::parseNative(rest, compact) : roll_command::parse(rest, compact);
        std::string expr = std::move(parsedRoll.expression);
        std::string reason = std::move(parsedRoll.reason);
        std::string attributeSource;
        if (auto named = attributeExpression(msg, rest)) {
            expr = std::move(named->expression);
            reason = std::move(named->reason);
            attributeSource = std::move(named->source) + "=";
        }
        // DiceScript accepts Unicode identifiers, so plain text such as
        // ".r 他带着西服去干洗店" parses as an (unknown) variable. Remember the
        // user's own expression (set after the N# prefix below): if it evaluates
        // to no number, Dice! treats the whole text as the reason for a default die.
        std::string userExpression;
        // Instance option: drop every reason and show only the result.
        const bool reasonsOff = cfg_.get<bool>("dice/roll_reason_disabled", false);


        // Multi-roll: "N#expr"
        int turns = 1;
        auto hashPos = expr.find('#');
        if (hashPos != std::string::npos) {
            const std::string count = expr.substr(0, hashPos);
            turns = parseIntOr(count, 1);
            // 轮数也可以掷骰：1d6#1d6。
            if (roll_command::hasNonDigit(count)) {
                const auto rolled = rollFor(msg, count);
                if (!rolled.ok()) return rollError(loc, rolled.error);
                turns = rolled.modifiedTotal;
            }
            expr = expr.substr(hashPos + 1);
        }
        if (turns < 1) return i18n_.tr(loc, "dice.roll.too_few");
        userExpression = expr;
        const std::string userText = trim(hashPos == std::string::npos ? restRaw : restRaw.substr(restRaw.find('#') + 1));
        // Multi-roll is capped at 10. Tell the user when they exceed it rather
        // than silently clamping (".r 12N#" → error stating the max).
        if (turns > 10)
            return i18n_.tr(loc, "dice.roll.too_many",
                {{"max", "10"}, {"n", std::to_string(turns)}});
        // COC weapon binding: ".r 手枪" rolls the damage expression saved via
        // ".st &手枪=1d6" (kept as a string, rolled fresh each time), else the
        // built-in damage of that weapon ("沙漠之鹰").
        std::string named = boundExpression(msg, userText);
        if (named.empty()) named = builtinExpression(msg, userText);
        if (!named.empty()) {
            expr = substituteFormulaAttrs(named, msg);
            reason = userText;
            userExpression.clear();
        } else if (expr.empty() && !reason.empty()) {
            std::string wexpr = boundExpression(msg, trim(reason));
            if (!wexpr.empty()) expr = wexpr;     // reason stays as the weapon name label
        }
        if (reasonsOff) reason.clear();
        if (expr.empty() && reason.empty()) {
            auto preset = cards_.getValueByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)), "__DefaultDiceExp");
            if (preset && preset->is_string()) expr = preset->get<std::string>();
        }
        auto defaultDie = [&] {
            std::string df = personalDefaultDice(msg);
            if (df.empty()) df = getGroupSetting(msg, "groupDefaultDice");  // 本群规则默认骰
            return "d" + (df.empty() ? std::string("100") : df);
        };
        // Text that is not a numeric expression becomes the reason (legacy Dice!).
        auto textAsReason = [&] {
            // `1d步枪`：人物卡上没有这个名称时，掷 1 颗默认骰，「步枪」是原因。
            size_t count = 0;
            while (count < userText.size() && std::isdigit(static_cast<unsigned char>(userText[count]))) ++count;
            const bool counted = count > 0 && count < userText.size() && std::tolower(userText[count]) == 'd'
                && command_spacing::nonAscii(userText, count + 1);
            if (!reasonsOff) reason = counted ? userText.substr(count + 1) : userText;
            expr = (counted ? userText.substr(0, count) : "") + defaultDie();
        };
        // 算式里有名称却没有骰子（`.r 手枪`、`.r手枪+1`）时整段是原因，不取人物卡上的数值；
        // 用 `.st &名称=…` 绑定过的名称除外。
        const bool bonusWord = !expr.empty() && std::string("bBpP").find(expr[0]) != std::string::npos
            && command_spacing::nonAscii(expr, 1);   // b力量
        if (containsText(expr) && (!containsLetter(expr) || bonusWord)
            && !cards_.getExpressionsByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)))
                .contains(CharacterCardStore::canonical(expr)))
            textAsReason();
        if (expr.empty()) {                       // default die (.set override)
            expr = defaultDie();
        } else {
            // 省略面数直接跟 ±修正（.rd-5 / .r-5 / .rd+5 / .r+5）：
            // 视同「当前默认骰 ± 修正」，与 .rd100-5（=1d100-5）语义一致，
            // 而不是把 -5 当作负数面数报错。
            const bool dWithMod = (expr[0] == 'd' || expr[0] == 'D') && expr.size() >= 2
                && (expr[1] == '+' || expr[1] == '-');
            // `.r -1d6` 是算式本身；`.r-5`、`.r +5` 是默认骰加修正。
            const bool bareMod = (expr[0] == '+' || expr[0] == '-') && expr.size() >= 2
                && std::isdigit(static_cast<unsigned char>(expr[1]))
                && expr.find_first_of("dD") == std::string::npos && (compact || !nativeOnly);
            if (dWithMod || bareMod) {
                std::string df = personalDefaultDice(msg);
                if (df.empty()) df = getGroupSetting(msg, "groupDefaultDice");
                const std::string def = "d" + (df.empty() ? std::string("100") : df);
                expr = dWithMod ? (def + expr.substr(1)) : (def + expr);
            }
        }

        if (turns == 1) if (auto drawn = rouletteReply(loc, msg, expr, reason)) return *drawn;

        // Multi-roll uses the same configured engine chain for every round.
        std::vector<std::string> results;
        for (int i = 0; i < turns; ++i) {
            auto result = evaluateExpression(msg, expr);
            // 内置表达式单独使用时，认不出的括号写法与原版一样整段算原因。
            if (i == 0 && !result.ok && expr == userExpression
                && (result.errorKey == "dice.error.non_numeric" || attributeMissing(msg, expr)
                    || (nativeOnly && result.unsupported && expr.find('(') != std::string::npos))) {
                textAsReason();
                result = evaluateExpression(msg, expr);
            }
            if (!result.ok) return result.errorKey.empty() ? rollError(loc, result.error) : i18n_.tr(loc, result.errorKey);
            if (!result.individualResults.empty())
                recordSimpleDiceResult(msg, expr, result.individualResults);
            noteRollInfo(msg, expr, reason, shortRollDetail(result));
            results.push_back(shortForm ? shortRollDetail(result) : attributeSource + result.detail);
        }
        return rollReply(loc, msg, reason, results);
    }


    // ─── Skill-check success levels (faithful to original RollSuccessLevel) ──

    using SuccessLevel = check_rules::SuccessLevel;

    /// COC7 success level under house rule @p rule (0-7), ported verbatim from
    /// the original RD::RollSuccessLevel. Rule is set per-group/user via .setcoc.
    static SuccessLevel rollSuccessLevel(int res, int rate, int rule = 0) {
        return check_rules::coc(res, rate, rule);
    }

    /// 海豹 commandInfo 的成功等级编码：-2 大失败 / -1 失败 / 1 成功 / 2 困难 / 3 极难 / 4 大成功。
    static int sealRank(SuccessLevel lv) {
        switch (lv) {
            case SuccessLevel::kCritical: return 4;
            case SuccessLevel::kExtreme:  return 3;
            case SuccessLevel::kHard:     return 2;
            case SuccessLevel::kRegular:  return 1;
            case SuccessLevel::kFailure:  return -1;
            case SuccessLevel::kFumble:   return -2;
        }
        return -1;
    }

    const char* levelKey(SuccessLevel lv) const {
        switch (lv) {
            case SuccessLevel::kCritical: return "dice.level.critical";
            case SuccessLevel::kExtreme:  return "dice.level.extreme";
            case SuccessLevel::kHard:     return "dice.level.hard";
            case SuccessLevel::kRegular:  return "dice.level.regular";
            case SuccessLevel::kFailure:  return "dice.level.failure";
            case SuccessLevel::kFumble:   return "dice.level.fumble";
        }
        return "dice.level.failure";
    }

    static std::string replyGrade(SuccessLevel lv) {
        switch (lv) {
            case SuccessLevel::kCritical: return "critical";
            case SuccessLevel::kExtreme: return "extreme";
            case SuccessLevel::kHard: return "hard";
            case SuccessLevel::kRegular: return "regular";
            case SuccessLevel::kFailure: return "failure";
            case SuccessLevel::kFumble: return "fumble";
        }
        return "failure";
    }

    // @p level is a rendered grade text (dice.level.* and friends), so a Markdown
    // label keeps its style inside the result instead of being escaped like input.
    static I18n::Args outcomeArgs(const std::string& nick, const std::string& attr,
                                 const std::string& reason, const std::string& roll,
                                 int result, int rate, const ReplyContent& level) {
        I18n::Args args{{"nick", nick}, {"attr", attr}, {"reason", reason}, {"roll", roll},
                {"res", roll}, {"result", std::to_string(result)}, {"rate", std::to_string(rate)}};
        putOutcome(args, level);
        return args;
    }
    static void putOutcome(I18n::Args& args, const ReplyContent& level) {
        I18n::putFragment(args, "level", level);
        I18n::putFragment(args, "outcome", level);
    }
    // @p args plus {level}: the grade text for @p lv, kept as a fragment.
    I18n::Args withLevel(Locale loc, SuccessLevel lv, I18n::Args args) const {
        I18n::putFragment(args, "level", i18n_.trFragment(loc, levelKey(lv)));
        return args;
    }

    // A family's own slot, else the standard one. The standard text cannot show
    // the family's results (SAN lost, new skill value, the other side), so when
    // it is the one used, the family's detail line is appended. A reply muted on
    // purpose (empty) stays empty.
    std::optional<std::string> outcomeCandidates(Locale loc, const std::string& family, const std::string& grade,
                                                 const I18n::Args& args, const std::string& detailVariant = {}) {
        size_t matched = 0;
        auto reply = i18n_.trCandidates(loc, check_reply::candidates(family, grade), args, &matched);
        if (!reply || matched == 0 || reply->empty()) return reply;
        const auto key = check_reply::detailKey(family, detailVariant);
        if (key.empty()) return reply;
        const auto detail = i18n_.tr(loc, key, args);
        if (!detail.empty() && detail != key) *reply += "\n" + detail;
        return reply;
    }

    std::string outcomeReply(Locale loc, const std::string& family, const std::string& grade,
                             const std::string& legacyKey, const I18n::Args& args) {
        if (auto reply = outcomeCandidates(loc, family, grade, args)) return *reply;
        return i18n_.tr(loc, legacyKey, args);
    }

    // .rx 心理学暗骰：每个成功等级对应一句自定义回执（参考原版 rx.lua）。
    const char* rxReceiptKey(SuccessLevel lv) const {
        switch (lv) {
            case SuccessLevel::kCritical: return "dice.rx.msg.critical";
            case SuccessLevel::kExtreme:  return "dice.rx.msg.extreme";
            case SuccessLevel::kHard:     return "dice.rx.msg.hard";
            case SuccessLevel::kRegular:  return "dice.rx.msg.regular";
            case SuccessLevel::kFailure:  return "dice.rx.msg.failure";
            case SuccessLevel::kFumble:   return "dice.rx.msg.fumble";
        }
        return "dice.rx.msg.failure";
    }

    /// `.wwh`、`.wh`、`.dxh`：骰池暗骰，结果私聊告知。
    std::optional<std::string> tryHandleHiddenPool(Locale loc, const Message& msg, const std::string& cmd, const Message& origin) {
        static const std::regex form("^(ww|w|dx)h(\\s*[^\\sA-Za-z][\\s\\S]*|\\s*)$", std::regex::icase);
        std::smatch match;
        if (!std::regex_match(cmd, match, form)) return std::nullopt;
        const std::string open = match[1].str() + match[2].str();
        auto out = std::tolower(static_cast<unsigned char>(open[0])) == 'w' ? tryHandleWW(loc, msg, open) : tryHandleDX(loc, msg, open);
        if (!out || out->empty()) return out;
        s_cmdInfo = nullptr;
        sendPrivate(origin, *out, msg);
        return i18n_.tr(loc, "dice.roll.hidden", {{"nick", displayName(msg)}});
    }

    /// `.ww 力量`、`.ww 力量+格斗a9`：人物卡属性作骰数。返回写在骰数位置的内容，没有属性时为空。
    std::string poolFromCard(const Message& msg, std::string& text) {
        const size_t space = (std::min)(text.find(' '), text.size());
        size_t end = 0;
        bool named = false;
        for (; end < space; ++end) {
            const unsigned char ch = static_cast<unsigned char>(text[end]);
            if (ch >= 0x80) named = true;
            else if (std::isalpha(ch) && end + 1 < space && std::isdigit(static_cast<unsigned char>(text[end + 1]))) break;
        }
        if (!named) return {};
        const std::string source = text.substr(0, end);
        const auto value = arith::evaluate(source, [&](const std::string& name) { return aiGetAttr(msg, name); }, arithRoller()).value;
        if (!value || *value < 1) return {};
        text = std::to_string(*value) + text.substr(end);
        return source;
    }
    /// 骰池的默认成功线：本团或人物卡的 `__DPTarget`，没有时为 8。
    int poolTarget(const Message& msg) const {
        if (gameActive(msg))
            if (const int line = parseIntOr(gGet(msg, "__DPTarget"), 0); line >= 1 && line <= 10) return line;
        const int line = cards_.getAttr(msg.senderId, cardScope(msg), "__DPTarget").value_or(0);
        return line >= 1 && line <= 10 ? line : 8;
    }

    // ─── Dice pool: .ww (success pool, d10, configurable explosion) ──

    std::optional<std::string> tryHandleWW(Locale loc, const Message& msg, const std::string& cmd) {
        // `.w` 与 `.ww` 相同，只显示结果。
        const std::string lower = toLower(cmd);
        const bool full = lower.rfind("ww", 0) == 0;
        if (!full) {
            const size_t first = lower[0] == 'w' ? lower.find_first_not_of(' ', 1) : std::string::npos;
            if (first == std::string::npos || !(std::isdigit(static_cast<unsigned char>(lower[first]))
                    || command_spacing::nonAscii(lower, first))) return std::nullopt;
        }
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        std::string rest = trim(cmd.substr(full ? 2 : 1));
        if (!full && command_spacing::nonAscii(rest, 0) && !aiGetAttr(msg, rest.substr(0, rest.find_first_of("+-*/aAcCkK ")))) return std::nullopt;
        if (const auto [verb, value] = splitCommand(rest); full && toLower(verb) == "set") return setPoolRule(loc, msg, value);   // 海豹的写法，同 .setww
        const std::string source = poolFromCard(msg, rest);
        if (auto reply = rollPoolByLeadEngine(loc, msg, rest, 'a', full ? RollView::kRounds : RollView::kShort)) return *reply;
        // `.ww 3#5`：同一骰池连掷。
        int turns = 1;
        if (const size_t hash = rest.find('#'); hash != std::string::npos && hash > 0
            && rest.find_first_not_of("0123456789") == hash) {
            turns = parseIntOr(rest.substr(0, hash), 11);
            rest = trim(rest.substr(hash + 1));
            if (turns > 10) return i18n_.tr(loc, "dice.roll.too_many", {{"max", "10"}, {"n", std::to_string(turns)}});
            if (turns < 1) return i18n_.tr(loc, "dice.roll.too_few");
        }
        const auto parsedPool = roll_command::parsePoolInput(rest);
        const std::string& poolSpec = parsedPool.expression;
        const std::string& reason = parsedPool.reason.empty() ? source : parsedPool.reason;
        // Legacy: .ww N [success-line] (10 explodes).  Extended Shiki-style:
        // .ww NaAcS+X — a=add/explosion line (default 10), c=success line
        // (default 8), +X=extra successes.  Whitespace is optional in the
        // extended form, so `.ww 10 a8 c7 +2` equals `.ww 10a8c7+2`.
        const auto rule = groupPoolRule(msg);
        int n = 0, addLine = rule ? rule->add : 10, successLine = rule ? rule->line : poolTarget(msg), sides = rule ? rule->sides : 10, bonus = 0;
        bool explicitAdd = false, explicitSuccess = false, explicitBonus = false;
        const bool extended = poolSpec.find_first_of("aAcCkKmM+") != std::string::npos;
        if (!extended) {
            std::istringstream iss(poolSpec);
            iss >> n;
            if (iss) { int t; if (iss >> t) successLine = t; }
            std::string extra;
            if (iss >> extra) return i18n_.tr(loc, "dice.pool.usage");
        } else {
            std::string spec;
            for (unsigned char ch : poolSpec) if (!std::isspace(ch)) spec.push_back(static_cast<char>(ch));
            size_t p = 0;
            auto readNumber = [&](int& out) {
                if (p >= spec.size() || !std::isdigit(static_cast<unsigned char>(spec[p]))) return false;
                long long value = 0;
                while (p < spec.size() && std::isdigit(static_cast<unsigned char>(spec[p]))) {
                    value = value * 10 + (spec[p++] - '0');
                    if (value > 1000000) return false;
                }
                out = static_cast<int>(value);
                return true;
            };
            if (!readNumber(n)) return i18n_.tr(loc, "dice.pool.usage");
            while (p < spec.size()) {
                char part = static_cast<char>(std::tolower(static_cast<unsigned char>(spec[p++])));
                int value = 0;
                if (part == 'a' && !explicitAdd && readNumber(value)) {
                    addLine = value; explicitAdd = true;
                } else if ((part == 'c' || part == 'k') && !explicitSuccess && readNumber(value)) {
                    successLine = value; explicitSuccess = true;
                } else if (part == 'm' && readNumber(value)) {
                    sides = value;
                    if (!explicitAdd) addLine = sides;
                } else if (part == '+' && !explicitBonus && readNumber(value)) {
                    bonus = value; explicitBonus = true;
                } else {
                    return i18n_.tr(loc, "dice.pool.usage");
                }
            }
        }
        if (n < 1 || sides < 2 || sides > 1000 || addLine < 2 || addLine > sides || successLine < 1 || successLine > sides || bonus < 0)
            return i18n_.tr(loc, "dice.pool.usage");
        if (n > 100) n = 100;

        // Keep the concise form users typed whenever it has the old defaults;
        // otherwise surface every active rule in the reply so the result can be
        // independently checked from the message alone.
        std::ostringstream notation;
        notation << n;
        if (explicitAdd || addLine != 10) notation << "a" << addLine;
        if (explicitSuccess || successLine != 8) notation << "c" << successLine;
        if (sides != 10) notation << "m" << sides;
        if (bonus) notation << "+" << bonus;

        static constexpr const char* kCircled[] = {
            "", "①", "②", "③", "④", "⑤", "⑥", "⑦", "⑧", "⑨", "⑩"
        };
        std::vector<std::string> results;
        for (int turn = 0; turn < turns; ++turn) {
            std::vector<std::vector<int>> rounds;
            std::vector<int> roundSuccesses;
            int successes = bonus, pool = n, rolled = 0;
            for (int round = 0; pool > 0 && round < 50 && rolled < 100000; ++round) {
                std::vector<int> dice;
                int explode = 0, thisRound = 0;
                for (int i = 0; i < pool && rolled < 100000; ++i, ++rolled) {
                    int v = die(sides);
                    dice.push_back(v);
                    if (v >= successLine) { ++thisRound; ++successes; }
                    if (v >= addLine) ++explode;
                }
                rounds.push_back(std::move(dice));
                roundSuccesses.push_back(thisRound);
                pool = explode;
            }

            std::ostringstream expr;
            expr << notation.str() << "=";
            for (size_t r = 0; r < rounds.size(); ++r) {
                if (r) expr << "+";
                expr << "{";
                for (size_t i = 0; i < rounds[r].size(); ++i) {
                    if (i) expr << ",";
                    const int v = rounds[r][i];
                    expr << (v < successLine ? std::to_string(v) : v <= 10 ? kCircled[v] : "<" + std::to_string(v) + ">");
                }
                expr << "}";
            }
            if (bonus) expr << "+" << bonus;
            expr << "=";
            for (size_t r = 0; r < roundSuccesses.size(); ++r) {
                if (r) expr << "+";
                expr << roundSuccesses[r];
            }
            if (bonus) expr << "+" << bonus;
            expr << "=" << successes;
            results.push_back(full ? expr.str() : notation.str() + "=" + std::to_string(successes));
        }

        if (!reason.empty() || turns > 1) return rollReply(loc, msg, reason, results);
        return i18n_.tr(loc, "dice.pool.result",
            {{"nick", displayName(msg)}, {"expr", results.front()}});
    }

    /// OneDice 或 DiceScript 排在最前时，骰池就是它们的普通算式；只写骰数时补上加骰线。
    std::optional<std::string> rollPoolByLeadEngine(Locale loc, const Message& msg, std::string text, char kind, RollView view) {
        const std::string lead = expressionOrder(msg).front();
        if (lead == "dicenext") return std::nullopt;
        const bool script = lead == "dicescript";
        const auto rule = kind == 'c' ? std::nullopt : groupPoolRule(msg);
        const std::string line = rule ? poolRuleText(*rule) : kind == 'c' ? "c10" : script ? "a10k8m10" : "a10";
        size_t begin = 0;
        const auto digits = [&](size_t i) { while (i < text.size() && std::isdigit(static_cast<unsigned char>(text[i]))) ++i; return i; };
        if (const size_t hash = digits(0); hash > 0 && hash < text.size() && text[hash] == '#') begin = text.find_first_not_of(' ', hash + 1);
        if (begin == std::string::npos) begin = text.size();
        const size_t end = digits(begin);
        const char next = end < text.size() ? static_cast<char>(std::tolower(static_cast<unsigned char>(text[end]))) : ' ';
        if (end > begin && (script ? std::string("dca").find(next) == std::string::npos
                                   : next == ' ' || std::string("+-*x/").find(next) != std::string::npos || (next & 0x80)))
            text.insert(end, line);
        if (script && view == RollView::kRounds) view = RollView::kFull;
        return rollByLeadEngine(loc, msg, text, false, view, (kind == 'c' && script ? "1" : "10") + line);
    }

    // ─── Double cross: .dx (routes to OneDice 'c' operator) ──

    /// 旧版 Dice 使用 `.rdx`，Dice!Next 早期实现使用 `.dx`；两者完全同义。
    /// `.rdx` 以 r 开头，若不在通用 `.r` 前拦截会被误当作骰子表达式。
    std::optional<std::string> tryHandleRdx(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("rdx", 0) != 0) return std::nullopt;
        return tryHandleDX(loc, msg, cmd.substr(1));
    }

    std::optional<std::string> tryHandleDX(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("dx", 0) != 0) return std::nullopt;
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        std::string rest = trim(cmd.substr(2));
        if (rest.empty() || std::isdigit(static_cast<unsigned char>(rest[0])))
            if (auto reply = rollPoolByLeadEngine(loc, msg, rest, 'c', RollView::kRounds)) return *reply;
        const auto parsedPool = roll_command::parsePoolInput(rest, true);
        const std::string& poolSpec = parsedPool.expression;
        const std::string& reason = parsedPool.reason;

        std::string lc = toLower(poolSpec);
        // a = OneDice 无限加骰骰池（WoD/数成功，≥加骰线重骰累加、数≥成功线个数），
        // 不同于双十字(c 求和)。交给 OneDice 引擎求值并展示全过程（与 .r 一致）。
        if (lc.find('a') != std::string::npos) {
            auto od = onedice::eval(poolSpec, 10, secure_random::die);   // 池默认 d10
            if (!od.ok) return i18n_.tr(loc, "dice.dx.usage");
            return i18n_.tr(loc, reason.empty() ? "dice.roll.result" : "dice.roll.result_reason",
                {{"nick", displayName(msg)}, {"reason", reason}, {"res", od.detail}});
        }

        // Parse "AcB[+/-modifier]" or legacy "A [B] [+/-modifier]".  The
        // modifier applies once, after all exploding rounds have been tallied.
        const auto dx = roll_command::parseDoubleCrossSpec(poolSpec);
        if (!dx.valid) return i18n_.tr(loc, "dice.dx.usage");
        int pool = dx.pool, crit = dx.critical, faces = 10;
        if (pool > 100) pool = 100;
        if (crit < 2) crit = 2;           // a critical line of 1 would loop forever
        if (crit > faces) crit = faces;

        // Replicate the OneDice double-cross algorithm (onedice.cpp applyCross),
        // but keep every round's dice so we can show the full process.
        std::vector<std::vector<int>> rounds;
        int live = pool, guard = 0;
        for (int r = 0; r < 100 && live > 0 && guard < 100000; ++r) {
            std::vector<int> dice; int next = 0;
            for (int i = 0; i < live; ++i) {
                int v = engine_.roll("1d" + std::to_string(faces)).modifiedTotal;
                dice.push_back(v); ++guard;
                if (v >= crit) ++next;
            }
            rounds.push_back(dice);
            live = next;
        }
        int total = 0;
        if (!rounds.empty()) {
            int mx = 0; for (int v : rounds.back()) if (v > mx) mx = v;
            total = (int)(rounds.size() - 1) * faces + mx;
        }

        // Build a readable process: a critical die is shown as <value,critical-line>
        // rather than a trailing '*', so both the trigger and its threshold are clear.
        std::ostringstream proc;
        proc << pool << "c" << crit;
        if (dx.hasModifier) proc << (dx.modifier >= 0 ? "+" : "") << dx.modifier;
        proc << "=";
        for (size_t r = 0; r < rounds.size(); ++r) {
            if (r) proc << "+";
            proc << "{";
            for (size_t i = 0; i < rounds[r].size(); ++i) {
                if (i) proc << ",";
                const int value = rounds[r][i];
                if (value >= crit) proc << "<" << value << "," << crit << ">";
                else proc << value;
            }
            proc << "}";
        }
        if (dx.hasModifier) proc << (dx.modifier >= 0 ? "+" : "") << dx.modifier;
        proc << "=" << (static_cast<long long>(total) + dx.modifier);

        const std::string nick = displayName(msg);
        return i18n_.tr(loc, reason.empty() ? "dice.roll.result" : "dice.roll.result_reason",
            {{"nick", nick}, {"reason", reason}, {"res", proc.str()}});
    }

    // ─── Opposed check: .rav / .rcv ──────────────────────────

    static int levelRank(SuccessLevel lv) {
        switch (lv) {
            case SuccessLevel::kCritical: return 5;
            case SuccessLevel::kExtreme:  return 4;
            case SuccessLevel::kHard:     return 3;
            case SuccessLevel::kRegular:  return 2;
            case SuccessLevel::kFailure:  return 1;
            case SuccessLevel::kFumble:   return 0;
        }
        return 0;
    }

    bool resolveSide(Locale loc, const Message& msg, const std::string& tok,
                     int& rate, std::string& label, std::string& err) {
        if (tok.empty()) { err = i18n_.tr(loc, "dice.rav.usage"); return false; }
        if (isAllDigits(tok)) { rate = parseIntOr(tok, 0); label = tok; return true; }
        if (arith::hasArithmetic(tok)) {   // 对抗双方同样支持 "力量+20-30"、"(力量+敏捷)/2"
            auto outcome = evaluateCheckExpression(msg, tok);
            if (!outcome || !outcome->value) {
                err = outcome && !outcome->missing.empty()
                    ? i18n_.tr(loc, "dice.check.no_card", {{"attr", outcome->missing}})
                    : i18n_.tr(loc, "dice.check.bad_expression", {{"expr", tok}});
                return false;
            }
            rate = (std::max)(*outcome->value, 1); label = tok + checkDiceNote(*outcome); return true;
        }
        std::string name = tok;
        const auto difficulty = legacy_args::takeDifficulty(name);   // 困难侦查
        auto v = checkAttribute(msg, name);
        // 「斗殴70」：写在技能名后面的数值代替人物卡上的。
        if (const size_t digit = name.find_first_of("0123456789"); !v && digit != std::string::npos && digit > 0
                && isAllDigits(name.substr(digit))) {
            v = parseIntOr(name.substr(digit), 0);
            name.resize(digit);
        }
        if (!v) { err = i18n_.tr(loc, "dice.check.no_card", {{"attr", tok}}); return false; }
        rate = difficulty.apply(*v); label = difficulty.label + name; return true;
    }

    std::optional<std::string> tryHandleRAV(Locale loc, const Message& msg, const std::string& cmd, const Message& opponent) {
        std::string lc = toLower(cmd);
        if (lc.rfind("rav", 0) != 0 && lc.rfind("rcv", 0) != 0) return std::nullopt;
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        std::string rest = trim(cmd.substr(3));
        const auto fixed = takeOpposedRolls(rest).value_or(std::pair{0, 0});
        if (fixed.first > 100 || fixed.second > 100) return i18n_.tr(loc, "dice.check.preview_range");

        std::vector<std::string> toks;
        std::istringstream iss(rest);
        std::string t;
        while (iss >> t) { std::string tl = toLower(t); if (tl == "vs") continue; toks.push_back(t); }
        const bool versus = msg.senderId != opponent.senderId;
        toks = opposedSides(toks, versus);
        if (toks.size() < 2) return i18n_.tr(loc, "dice.rav.usage");

        int rateA = 0, rateB = 0; std::string la, lb, err;
        if (!resolveSide(loc, msg, toks[0], rateA, la, err)) return err;
        if (!resolveSide(loc, opponent, toks[1], rateB, lb, err)) return err;
        const std::string skillA = la;
        if (versus) {
            la = displayName(msg) + " " + la;
            lb = displayName(opponent) + " " + lb;
        }

        auto rA = engine_.roll(fixed.first ? std::to_string(fixed.first) : "1d100");
        auto rB = engine_.roll(fixed.second ? std::to_string(fixed.second) : "1d100");
        int crule = getCocRule(msg);
        SuccessLevel lvA = rollSuccessLevel(rA.modifiedTotal, rateA, crule);
        SuccessLevel lvB = rollSuccessLevel(rB.modifiedTotal, rateB, crule);
        int rankA = levelRank(lvA), rankB = levelRank(lvB);

        std::string outcomeKey;
        if (rankA > rankB) outcomeKey = "dice.rav.a_wins";
        else if (rankB > rankA) outcomeKey = "dice.rav.b_wins";
        else if (rankA >= 2 && opposedRule(msg) == 1 && rateA != rateB)
            outcomeKey = rateA > rateB ? "dice.rav.a_wins" : "dice.rav.b_wins";
        else if (rankA >= 2 && opposedRule(msg) == 2 && rA.modifiedTotal != rB.modifiedTotal)
            outcomeKey = (rA.modifiedTotal < rB.modifiedTotal) ? "dice.rav.a_wins" : "dice.rav.b_wins";
        else outcomeKey = "dice.rav.tie";
        if (!fixed.first && rankA >= 2 && outcomeKey == "dice.rav.a_wins") markGrowth(msg, skillA);

        const std::string nick = displayName(msg);
        const std::string grade = outcomeKey == "dice.rav.a_wins" ? "regular" :
            outcomeKey == "dice.rav.b_wins" ? "failure" : "tie";
        const auto outcome = i18n_.trFragment(loc, outcomeKey, {{"a", la}, {"b", lb}});
        auto args = outcomeArgs(nick, la, "", rA.formattedOutput + " vs " + rB.formattedOutput,
            rA.modifiedTotal, rateA, outcome);
        args.insert({{"la", la}, {"ra", std::to_string(rA.modifiedTotal)},
            {"va", std::to_string(rateA)},
            {"lb", lb}, {"rb", std::to_string(rB.modifiedTotal)},
            {"vb", std::to_string(rateB)}});
        I18n::putFragment(args, "lva", i18n_.trFragment(loc, levelKey(lvA)));
        I18n::putFragment(args, "lvb", i18n_.trFragment(loc, levelKey(lvB)));
        return outcomeReply(loc, "opposed", grade, "dice.rav.result", args);
    }

    // ─── BRP（基础角色扮演）规则 .ba / .bav ──────────────────────
    // d100 低骰：roll ≤ 技能 成功。等级（参考 BRP 检定表）：
    //   大成功 ≤ 技能/20(至少1) · 特殊成功 ≤ 技能/5 · 成功 ≤ 技能 · 失败 > 技能
    //   大失败：掷出 100 必为大失败；失败且掷出 99 也为大失败。
    static SuccessLevel brpSuccessLevel(int roll, int skill) {
        return check_rules::brp(roll, skill);
    }
    const char* brpLevelKey(SuccessLevel lv) const {
        switch (lv) {
            case SuccessLevel::kCritical: return "dice.brp.critical";   // 大成功
            case SuccessLevel::kExtreme:  return "dice.brp.special";    // 特殊成功
            case SuccessLevel::kRegular:  return "dice.brp.success";    // 成功
            case SuccessLevel::kFumble:   return "dice.brp.fumble";     // 大失败
            default:                      return "dice.brp.failure";    // 失败
        }
    }

    std::optional<std::string> tryHandleBrpResist(Locale loc, const Message& msg, const std::string& cmd,
                                                  const Message& opponent) {
        if (!toLower(cmd).starts_with("bav") || (cmd.size() > 3 && std::isalpha(static_cast<unsigned char>(cmd[3]))))
            return std::nullopt;
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        return handleBrpResist(loc, msg, opponent, trim(cmd.substr(3)));
    }

    std::optional<std::string> tryHandleBrpCheck(Locale loc, const Message& msg, const std::string& cmd) {
        if (!toLower(cmd).starts_with("ba") || (cmd.size() > 2 && std::isalpha(static_cast<unsigned char>(cmd[2]))))
            return std::nullopt;
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        return handleBrpCheck(loc, msg, trim(cmd.substr(2)));
    }

    // .ba <技能|属性> [成功率] [原因]，支持 @某人 代骰、内联成功率、连掷 N#。
    std::optional<std::string> handleBrpCheck(Locale loc, const Message& msg, const std::string& restRaw) {
        std::string s = trim(restRaw);
        int multi = 1;
        if (auto hp = s.find('#'); hp != std::string::npos) {
            std::string n = s.substr(0, hp);
            if (isAllDigits(n)) { multi = parseIntOr(n, 1); s = trim(s.substr(hp + 1)); }
        }
        if (multi < 1) multi = 1; if (multi > 10) multi = 10;

        std::string target = atTarget(msg);
        std::string attr, reason, err; int rate = 0;
        if (!resolveRate(loc, msg, s, attr, rate, reason, err, target)) return err;
        std::string forWhom = target.empty() ? "" : "@" + target + " ";
        std::string label = forWhom + attr;
        const std::string nick = displayName(msg);

        std::string out;
        for (int i = 0; i < multi; ++i) {
            auto r = engine_.roll("1d100");
            if (!r.ok()) return i18n_.tr(loc, "dice.error.roll", {{"error", r.error}});
            SuccessLevel lv = brpSuccessLevel(r.modifiedTotal, rate);
            recordRollStat(msg, attr, lv);
            if (i) out += "\n";
            out += outcomeReply(loc, "brp", lv == SuccessLevel::kExtreme ? "special" : replyGrade(lv),
                reason.empty() ? "dice.brp.result" : "dice.brp.result_reason",
                outcomeArgs(nick, label, reason, r.formattedOutput, r.modifiedTotal,
                    rate, i18n_.trFragment(loc, brpLevelKey(lv))));
        }
        return out;
    }

    // .bav <主动> <被动>：BRP 抵抗表。目标% = 50 + (主动 − 被动)×5，1d100 ≤ 目标 → 主动方成功。
    std::optional<std::string> handleBrpResist(Locale loc, const Message& msg, const Message& opponent, const std::string& rest) {
        std::vector<std::string> toks;
        std::istringstream iss(rest); std::string t;
        while (iss >> t) { std::string tl = toLower(t); if (tl == "vs" || tl == "对" || tl == "\xe5\xaf\xb9\xe6\x8a\x97") continue; toks.push_back(t); }
        const bool versus = msg.senderId != opponent.senderId;
        if (versus && toks.size() == 1) toks.push_back(toks.front());
        if (toks.size() < 2) return i18n_.tr(loc, "dice.brp.resist_usage");

        int actV = 0, pasV = 0; std::string la, lb, err;
        if (!resolveSide(loc, msg, toks[0], actV, la, err)) return err;
        if (!resolveSide(loc, opponent, toks[1], pasV, lb, err)) return err;
        if (versus) {
            la = displayName(msg) + " " + la;
            lb = displayName(opponent) + " " + lb;
        }
        int targetPct = 50 + (actV - pasV) * 5;        // 抵抗表目标值
        int shown = targetPct < 1 ? 1 : (targetPct > 99 ? 99 : targetPct);  // 显示用钳到 1..99（仍各留一线）
        auto r = engine_.roll("1d100");
        if (!r.ok()) return i18n_.tr(loc, "dice.error.roll", {{"error", r.error}});
        bool win = r.modifiedTotal <= targetPct;       // 实际判定用未钳目标
        const std::string nick = displayName(msg);
        const auto outcome = i18n_.trFragment(loc, win ? "dice.brp.resist_win" : "dice.brp.resist_lose", {{"a", la}, {"b", lb}});
        auto args = outcomeArgs(nick, la, "", r.formattedOutput, r.modifiedTotal, shown, outcome);
        args.insert({{"la", la}, {"lb", lb},
            {"va", std::to_string(actV)}, {"vb", std::to_string(pasV)},
            {"target", std::to_string(shown)}});
        return outcomeReply(loc, "resist", win ? "regular" : "failure", "dice.brp.resist", args);
    }

    std::optional<std::string> tryHandleCheck(Locale loc, const Message& msg,
                                              const std::string& cmd, const Message& origin) {
        if (cmd.size() < 2) return std::nullopt;
        char c0 = static_cast<char>(std::tolower(static_cast<unsigned char>(cmd[0])));
        char c1 = static_cast<char>(std::tolower(static_cast<unsigned char>(cmd[1])));
        if (c0 != 'r' || (c1 != 'a' && c1 != 'c')) return std::nullopt;
        if (!groupFeatureEnabled(msg, "roll")) return std::string();

        size_t j = 2;
        bool hidden = false;
        // .rah / .rch 暗检定: 'h' right after ra/rc, BUT only when the next char
        // isn't an ASCII letter — so ".ra hp"/".rahp" still read attribute "hp".
        if (j < cmd.size() && (cmd[j] == 'h' || cmd[j] == 'H')) {
            char nx = (j + 1 < cmd.size()) ? cmd[j + 1] : ' ';
            if (!std::isalpha(static_cast<unsigned char>(nx))) { hidden = true; ++j; }
        }
        // `.ra_侦查`、`.rc _侦查`：原版的另一种暗检定写法。
        if (const size_t mark = cmd.find_first_not_of(' ', j); mark != std::string::npos && cmd[mark] == '_') {
            hidden = true;
            j = mark + 1;
        }
        // In DND mode, .rc is a d20 ability/skill check (.ra stays COC d100).
        if (c1 == 'c' && dndModeOn(msg)) {
            auto out = handleDndCheck(loc, msg, trim(cmd.substr(j)));
            if (hidden) {
                s_cmdInfo = nullptr;
                sendPrivate(origin, out, msg);
                return i18n_.tr(loc, "dice.check.hidden", {{"nick", displayName(msg)}, {"attr", trim(cmd.substr(j))}});
            }
            return out;
        }
        // 黏着形（".rapass23"，b/p 与 ra/rc 之间无空格）→ b/p 可吃后随 ASCII 字母技能，
        // 即 ".rapass23" 按「最长指令优先」= .rap ass 23；空格形 ".ra pass 23" 仍检定 pass。
        bool glued = j < cmd.size() && cmd[j] != ' ';
        auto out = handleCheck(loc, msg, trim(cmd.substr(j)), origin, hidden, glued);
        if (hidden) s_cmdInfo = nullptr;
        return out;
    }

    // Both ordinary checks and temporary +/- adjustments must resolve the same
    // stored/linked/derived value, from the checked player's bound card.
    std::optional<int> checkAttribute(const Message& msg, const std::string& name) const {
        if (coc7rRule(msg, "skills")) return coc7rAttr(msg, name);
        auto value = cards_.getAttr(msg.senderId, cardScope(msg), name);
        if (!value) value = evalStrAttr(msg, CharacterCardStore::canonical(name));
        if (!value) value = derivedAttr(msg, name);
        if (!value) value = defaultAttr(name);
        return value;
    }

    /// ".ra(1)50" fixes the D100; "(力量+敏捷)/2" or "(str+dex)" is a skill expression.
    /// A preview holds only numbers and dice and is not followed by an operator.
    static bool isFixedRollPreview(const CheckRollOverride& parsed) {
        if (!parsed.rest.empty() && arith::isOperator(parsed.rest[0])) return false;
        for (unsigned char c : parsed.expression)
            if (c >= 0x80 || (std::isalpha(c) && c != 'd' && c != 'D')) return false;
        return true;
    }
    /// Dice inside check/attribute arithmetic use the configured secure random source.
    static arith::Roller arithRoller() {
        return [](int count, int faces) -> std::optional<long long> {
            long long total = 0;
            for (int i = 0; i < count; ++i) total += secure_random::die(faces);
            return total;
        };
    }
    /// Evaluates a check expression. "力量60+10" uses the inline 60 instead of the card
    /// value; other names resolve through checkAttribute (card, derived, defaults, coc7r).
    std::optional<arith::Result> evaluateCheckExpression(const Message& msg, const std::string& expr) {
        std::string formula = expr;
        const size_t digit = expr.find_first_of("0123456789");
        const size_t op = expr.find_first_of("+-*/%^()");
        if (digit != std::string::npos && digit > 0 && digit < op
            && expr.substr(0, digit).find_first_of("+-*/%^()") == std::string::npos)
            formula = expr.substr(digit);
        auto outcome = arith::evaluate(formula, [&](const std::string& name) { return checkAttribute(msg, name); },
                                       arithRoller());
        // 取高、奖励骰等写法交给所选的表达式引擎，如 侦查+2d10k1。
        static const std::regex dice("\\d*[dD]\\d+[A-Za-z]");
        if (!outcome.value && std::regex_search(formula, dice)) {
            if (const auto rolled = rollFor(msg, formula); rolled.ok()) {
                outcome.value = rolled.modifiedTotal;
                outcome.missing.clear();
            }
        }
        return outcome;
    }
    /// "(7)" or "(7,3)" after a label whose expression rolled dice; empty otherwise.
    static std::string checkDiceNote(const arith::Result& outcome) {
        if (outcome.diceTrace.empty()) return {};
        std::string note;
        size_t at = 0;
        while ((at = outcome.diceTrace.find('=', at)) != std::string::npos) {
            const size_t end = outcome.diceTrace.find(',', at);
            if (!note.empty()) note += ",";
            note += outcome.diceTrace.substr(at + 1, end == std::string::npos ? std::string::npos : end - at - 1);
            if (end == std::string::npos) break;
            at = end;
        }
        return "(" + note + ")";
    }

    /// Parse ".ra" arguments: `<属性>[成功率] [原因]`. Whitespace is the separator
    /// (faithful to original), so a trailing reason is NEVER folded into the
    /// attribute/value. Forms handled: "力量"、"力量 哈哈"、"力量 60"、"力量 60 攻击"、
    /// "力量60"、"力量60 攻击"、"60"（仅数值）.
    /// Returns false (and fills @p err) if no rate can be determined.
    /// .rad 后面的内容是不是在指定技能（而不是一句理由）。
    ///   「侦查50」「侦查50 理由」「力量+20」：是；卡上或规则里有的技能名（「侦查」「侦查 理由」）：是；
    ///   「打了3次怪」（数字后紧跟文字）、「打了 3 次」（不认识的名字后跟数字）：不是。
    bool looksLikeSkillSpec(const Message& msg, const std::string& text, const std::string& cardUser) const {
        std::string s = trim(text);
        size_t sp = s.find(' ');
        std::string first = sp == std::string::npos ? s : s.substr(0, sp);
        std::string remainder = sp == std::string::npos ? std::string() : trim(s.substr(sp + 1));
        auto perspective = msg;
        if (!cardUser.empty()) perspective.senderId = cardUser;
        if (arith::hasArithmetic(first)) return true;
        size_t d = first.find_first_of("0123456789");
        if (d != std::string::npos) {
            size_t e = d;
            while (e < first.size() && std::isdigit(static_cast<unsigned char>(first[e]))) ++e;
            return e == first.size();   // 数字必须在技能名末尾
        }
        if (checkAttribute(perspective, first)) return true;
        return false;
    }

    bool resolveRate(Locale loc, const Message& msg, const std::string& rest,
                     std::string& attr, int& rate, std::string& reason, std::string& err,
                     const std::string& cardUser = "") {
        const std::string owner = cardUser.empty() ? msg.senderId : cardUser;  // .ra @某人 用对方卡
        std::string s = trim(rest);
        // First whitespace-delimited token = the attribute (may carry an inline rate).
        size_t sp = s.find(' ');
        std::string first = (sp == std::string::npos) ? s : s.substr(0, sp);
        std::string remainder = (sp == std::string::npos) ? "" : trim(s.substr(sp + 1));

        // Arithmetic on a skill or rate, shared by every check command through
        // arith::evaluate: "力量+20-30"、"力量*2"、"(力量+敏捷)/2"、"侦查+1d10"、
        // "60+10"、"力量60+10"（内联数值代替卡值），以及空格分开的 "力量 +20 -30 攻击"。
        {
            std::string expr = first, rest = remainder;
            while (!rest.empty()) {
                const size_t next = rest.find(' ');
                const std::string token = next == std::string::npos ? rest : rest.substr(0, next);
                if (!arith::isModifierTail(token)) break;
                expr += token;
                rest = next == std::string::npos ? std::string() : trim(rest.substr(next + 1));
            }
            auto perspective = msg; perspective.senderId = owner;
            // 「步枪/霰弹枪」是技能名，不是除法。
            const bool skillName = expr == first && first.find('/') != std::string::npos && checkAttribute(perspective, first);
            if (!skillName && arith::hasArithmetic(expr)) {
                if (auto outcome = evaluateCheckExpression(perspective, expr)) {
                    if (!outcome->value) {
                        // A name that itself contains '-' (e.g. "Cthulhu-Mythos") stays a plain name.
                        const bool plainName = expr == first && !outcome->missing.empty()
                            && checkAttribute(perspective, first).has_value();
                        if (!plainName) {
                            err = outcome->missing.empty()
                                ? i18n_.tr(loc, "dice.check.bad_expression", {{"expr", expr}})
                                : i18n_.tr(loc, "dice.check.no_card", {{"attr", outcome->missing}});
                            return false;
                        }
                    } else {
                        rate = (std::max)(*outcome->value, 1);
                        attr = expr + checkDiceNote(*outcome);   // display "力量+20-30"、"侦查+1d10(7)"
                        reason = rest;
                        return true;
                    }
                }
            }
        }

        // Inline rate inside the first token, e.g. "力量60".
        size_t d = first.find_first_of("0123456789");
        if (d != std::string::npos) {
            attr = trim(first.substr(0, d));
            size_t e = d;
            while (e < first.size() && std::isdigit(static_cast<unsigned char>(first[e]))) ++e;
            rate = parseIntOr(first.substr(d, e - d), 0);
            std::string tail = trim(first.substr(e));   // anything after the digits in the token
            reason = trim(tail.empty() ? remainder : tail + " " + remainder);
            return true;
        }

        // First token is a pure name.
        attr = first;
        if (attr.empty()) { err = i18n_.tr(loc, "dice.check.need_value"); return false; }

        // Is the NEXT token a number? → that's the rate; the rest is the reason.
        if (!remainder.empty()) {
            size_t sp2 = remainder.find(' ');
            std::string t1 = (sp2 == std::string::npos) ? remainder : remainder.substr(0, sp2);
            if (isAllDigits(t1)) {
                rate = parseIntOr(t1, 0);
                reason = (sp2 == std::string::npos) ? "" : trim(remainder.substr(sp2 + 1));
                return true;
            }
        }

        // No inline/next rate → read the value from the card; remainder is the reason.
        auto perspective = msg; perspective.senderId = owner;
        auto v = checkAttribute(perspective, attr);
        if (!v) { err = i18n_.tr(loc, "dice.check.no_card", {{"attr", attr}}); return false; }
        rate = *v;
        reason = remainder;
        return true;
    }

    /// Format a check reply given a precomputed roll (so .ra and .rb/.rp share it).
    std::string formatCheck(Locale loc, const Message& msg, const std::string& attr,
                            int rate, const std::string& reason,
                            const std::string& rollDetail, int rollValue,
                            bool recordStats = true, const std::string& family = "standard",
                            int rounds = 1, bool* compatibilityPrefix = nullptr,
                            const legacy_args::Difficulty& difficulty = {}, const std::string& skill = "") {
        SuccessLevel lv = rollSuccessLevel(rollValue, rate, getCocRule(msg));
        // 简单难度的成功率已经加倍，原成功率以内只算成功。
        if (difficulty.multiply > 1 && lv == SuccessLevel::kHard) lv = SuccessLevel::kRegular;
        if (difficulty.automatic && lv == SuccessLevel::kFailure) lv = SuccessLevel::kRegular;
        if (recordStats) {
            recordRollStat(msg, skill.empty() ? attr : skill, lv);   // accumulate per-skill for .hiy 统计
            if (levelRank(lv) >= 2 && family != "bonus") markGrowth(msg, skill.empty() ? attr : skill);
            recordDiceSamples(msg, 100, {rollValue});
            // 海豹 cmd=ra 项。version=101 让染色器按「检定值,出目」输出，而不是旧版的
            // 「属性值,检定值」；rank 用海豹的 -2..4 编码。
            addCommandInfoItem("ra", "coc7", displayNameRaw(msg),
                {{"expr1", "D100"}, {"expr2", attr}, {"outcome", rollValue}, {"attrVal", rate},
                 {"checkVal", rate}, {"rank", sealRank(lv)}, {"version", 101}},
                {{"cocRule", getCocRule(msg)}});
        }
        const std::string nick = displayName(msg);
        const auto grade = replyGrade(lv);
        auto args = outcomeArgs(nick, attr, reason, rollDetail, rollValue, rate, i18n_.trFragment(loc, levelKey(lv)));
        args["command"] = trim(msg.content);
        if (rounds == 1)
            if (auto oldLevel = i18n_.trConfiguredFragment(loc, legacy_check_replies::single(grade), args)) putOutcome(args, *oldLevel);
        if (auto result = i18n_.trCandidates(loc, check_reply::candidates(family, grade), args)) return *result;
        const std::string nativeKey = reason.empty() ? "dice.check.result" : "dice.check.result_reason";
        // An explicit Next template wins over an imported partial prefix.
        if (!i18n_.hasConfigured(loc, nativeKey) &&
            (i18n_.hasConfigured(loc, "dice.compat.check.prefix") || i18n_.hasConfigured(loc, "dice.compat.check.prefix_reason"))) {
            std::string prefix;
            if (!compatibilityPrefix || !*compatibilityPrefix) {
                prefix = i18n_.tr(loc, reason.empty() ? "dice.compat.check.prefix" : "dice.compat.check.prefix_reason", args);
                if (compatibilityPrefix) *compatibilityPrefix = true;
            }
            return prefix + rollDetail + "/" + std::to_string(rate) + " " + args["level"];
        }
        return i18n_.tr(loc, nativeKey, args);
    }

    // ─── 好感度系统 (DiceFavor) ──────────────────────────────
    // Favor is stored per (platform, user) on the player profile.

    int getFavor(const std::string& platform, const std::string& uid) const {
        auto* st = db_.getStorage(); if (!st) return 0;
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<PlayerProfileRow>(
                orm::where(orm::c(&PlayerProfileRow::platform) == platform
                    and orm::c(&PlayerProfileRow::userId) == uid), orm::limit(1));
            if (!rows.empty()) return rows.front().favor;
        } catch (...) {}
        return 0;
    }
    void setFavorValue(const std::string& platform, const std::string& uid, int favor) {
        auto* st = db_.getStorage(); if (!st || uid.empty()) return;
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<PlayerProfileRow>(
                orm::where(orm::c(&PlayerProfileRow::platform) == platform
                    and orm::c(&PlayerProfileRow::userId) == uid), orm::limit(1));
            if (rows.empty()) {
                PlayerProfileRow r; r.platform = platform; r.userId = uid; r.favor = favor;
                r.createdAt = nowIso(); st->insert(r);
            } else { auto r = rows.front(); r.favor = favor; st->update(r); }
        } catch (...) {}
    }
    // ─── C：用户权限阶梯（对齐原版 nTrust）──────────────────────
    static constexpr int kTrustBanned  = -1;   // 拉黑（预留；另有 BanlistRow 黑名单）
    static constexpr int kTrustNormal  = 0;    // 普通用户
    static constexpr int kTrustTrusted = 1;    // 信任层（1-3）
    static constexpr int kTrustAdmin   = 4;    // 管理员
    static constexpr int kTrustSelf    = 255;  // 骰娘自身
    static constexpr int kTrustMaster  = 256;  // Master（骰主）

    /// C：账号别名（原版 TinyList）——把别名账号映射到主账号，信任跟人不跟号。
    /// config dice/aliases: [{platform, alias, main}]（platform 空=任意平台）。未命中返回原 id。
    std::string resolveAlias(const std::string& platform, const std::string& uid) const {
        try {
            auto arr = cfg_.get<nlohmann::json>("dice/aliases", nlohmann::json::array());
            if (arr.is_array())
                for (auto& a : arr) {
                    if (!a.is_object() || a.value("alias", std::string()) != uid) continue;
                    std::string p = a.value("platform", std::string());
                    if (p.empty() || p == platform) return a.value("main", uid);
                }
        } catch (...) {}
        return uid;
    }
    int getTrust(const std::string& platform, const std::string& uidRaw) const {
        auto* st = db_.getStorage(); if (!st || uidRaw.empty()) return 0;
        std::string uid = resolveAlias(platform, uidRaw);   // 别名 → 主号（原版 TinyList）
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<PlayerProfileRow>(
                orm::where(orm::c(&PlayerProfileRow::platform) == platform
                    and orm::c(&PlayerProfileRow::userId) == uid), orm::limit(1));
            if (!rows.empty()) return rows.front().trustLevel;
        } catch (...) {}
        return 0;
    }
    void setTrust(const std::string& platform, const std::string& uidRaw, int level) {
        auto* st = db_.getStorage(); if (!st || uidRaw.empty()) return;
        std::string uid = resolveAlias(platform, uidRaw);   // 别名写主号，信任跟人
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<PlayerProfileRow>(
                orm::where(orm::c(&PlayerProfileRow::platform) == platform
                    and orm::c(&PlayerProfileRow::userId) == uid), orm::limit(1));
            if (rows.empty()) { PlayerProfileRow r; r.platform = platform; r.userId = uid;
                                r.trustLevel = level; r.createdAt = nowIso(); st->insert(r); }
            else { auto r = rows.front(); r.trustLevel = level; st->update(r); }
        } catch (...) {}
    }
    // 有效权限等级：Master=256、骰娘自身=255，否则读人物档 trustLevel。所有权限门控用它。
    // 别名账号先归并到主号（原版 trustedQQ 里 TinyList 在 master 判断之前生效）。
    int trustOf(const std::string& platform, const std::string& uidRaw, const std::string& selfId = "",
                const std::string& adapterId = {}) const {
        std::string uid = resolveAlias(platform, uidRaw);
        if (isMaster(platform, uid, adapterId)) return kTrustMaster;
        if (!selfId.empty() && (uid == selfId || uidRaw == selfId)) return kTrustSelf;
        return getTrust(platform, uid);
    }
    int trustOf(const Message& msg) const { return trustOf(msg.platform, msg.senderId, msg.selfId); }
    int trustCommandLevel(const Message& msg) const {
        // 与 .admin 一致，按当前机器人识别骰主。官机群聊不能用映射出的号码鉴权。
        if (isMaster(msg)) return kTrustMaster;
        if (msg.platform == "qq_official" && msg.type == MessageType::kGroup) return 0;
        return trustOf(msg);
    }
    /// C：发送者对本群的有效权限（对齐原版 getGroupTrust，DiceEvent.cpp:4695）：
    /// 个人信任 >0 直接用；否则 群管=0、普通成员=-1、非群上下文=-2。
    /// .group 选项等按门槛（原版 mChatConf：0=群管可设，2/3=信任层，4=管理员）门控。
    int groupTrustOf(const Message& msg) const {
        int t = trustOf(msg);
        if (t > 0) return t;
        if (msg.type == MessageType::kGroup && !msg.targetId.empty())
            return senderIsGroupAdmin(msg) ? 0 : -1;
        return -2;
    }

    int senderTrust(const Message& msg) const {
        if (actsAsBot(msg)) return kTrustMaster - 1;
        // 官方群消息没有可验证的发送者 QQ，不能沿用绑定后的信任等级做鉴权。
        if (msg.platform == "qq_official" && msg.type == MessageType::kGroup) return 0;
        auto* st = db_.getStorage(); if (!st) return 0;
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<PlayerProfileRow>(
                orm::where(orm::c(&PlayerProfileRow::platform) == msg.platform
                    and orm::c(&PlayerProfileRow::userId) == msg.senderId), orm::limit(1));
            if (!rows.empty()) return rows.front().trustLevel;
        } catch (...) {}
        return 0;
    }
    /// i18n title key for a favor value (tiered ladder).
    std::string favorTitleKey(int favor) const {
        if (favor < 0)    return "favor.title.hostile";
        if (favor < 30)   return "favor.title.stranger";
        if (favor < 60)   return "favor.title.friendly";
        if (favor < 100)  return "favor.title.close";
        if (favor < 200)  return "favor.title.intimate";
        return "favor.title.lover";
    }

    /// Faithful DiceFavor growth: roll(1..face); if roll<=favor and roll!=face → no
    /// growth (harder as favor rises); else gain 1d10. Returns the gain, or -1.
    int favorGrow(const std::string& platform, const std::string& uid) {
        int favor = getFavor(platform, uid);
        int face = 100;
        int roll = engine_.roll("1d" + std::to_string(face)).modifiedTotal;
        if (roll <= favor && roll != face) return -1;     // growth failed
        int g = engine_.roll("1d10").modifiedTotal;
        setFavorValue(platform, uid, favor + g);
        return g;
    }

    /// Resolve the display name for a profile row (nickname → id).
    std::string profileName(const PlayerProfileRow& r) const {
        return r.nickname.empty() ? r.userId : r.nickname;
    }

    // .favor / 好感 family. Detects English ".favor …" and Chinese 好感* prefixes.
    static bool isFavorCmd(const std::string& cmd) {
        std::string lc = toLower(cmd);
        if (lc.rfind("favor", 0) == 0) return true;
        const char* zh[] = {"\xe5\xa5\xbd\xe6\x84\x9f",                 // 好感
                            "\xe7\xbe\xa4\xe5\x86\x85\xe5\xa5\xbd\xe6\x84\x9f", // 群内好感
                            "\xe5\xbc\xba\xe5\x88\xb6\xe5\xa5\xbd\xe6\x84\x9f"}; // 强制好感
        for (auto* w : zh) if (cmd.rfind(w, 0) == 0) return true;
        return false;
    }

    std::optional<std::string> tryHandleFavor(Locale loc, const Message& msg, const std::string& cmd) {
        if (!isFavorCmd(cmd)) return std::nullopt;
        return handleFavor(loc, msg, cmd);
    }

    std::string handleFavor(Locale loc, const Message& msg, const std::string& cmd) {
        std::string lc = toLower(cmd);
        auto has = [&](const char* s) { return cmd.find(s) != std::string::npos; };
        // Determine subcommand.
        std::string sub;
        std::string rest;
        if (lc.rfind("favor", 0) == 0) {
            std::string r = trim(cmd.substr(5));
            auto sp = r.find(' ');
            std::string w = toLower(sp == std::string::npos ? r : r.substr(0, sp));
            if (w == "rank" || w == "grouprank" || w == "grow" || w == "add" || w == "set" ||
                w == "clr" || w == "clear") { sub = (w == "clear") ? "clr" : w; rest = (sp == std::string::npos) ? "" : trim(r.substr(sp + 1)); }
            else { sub = ""; rest = r; }   // bare show (r may hold @/number)
        } else {
            if (has("\xe6\x8e\x92\xe8\xa1\x8c")) sub = has("\xe7\xbe\xa4") ? "grouprank" : "rank"; // 排行 / 群
            else if (has("\xe6\x88\x90\xe9\x95\xbf")) sub = "grow";   // 成长
            else if (has("\xe8\xa6\x86\xe5\x86\x99")) sub = "set";    // 覆写
            else if (has("\xe6\x93\xa6\xe9\x99\xa4") || has("\xe6\xb8\x85\xe9\x99\xa4")) sub = "clr"; // 擦除/清除
            else if (has("\xe5\xa2\x9e\xe5\x8a\xa0") || cmd.rfind("\xe5\xbc\xba\xe5\x88\xb6\xe5\xa5\xbd\xe6\x84\x9f", 0) == 0) sub = "add"; // 增加/强制好感
            else sub = "";
            rest = cmd;
        }

        if (sub == "rank") return favorRank(loc, msg);
        if (sub == "grouprank") return favorGroupRank(loc, msg);

        // Numbers + @target for the remaining ops.
        std::vector<long long> nums;
        { std::string cur; auto flush = [&]() { if (!cur.empty()) { try { nums.push_back(std::stoll(cur)); } catch (...) {} cur.clear(); } };
          for (size_t i = 0; i < rest.size(); ++i) { char c = rest[i];
            if (std::isdigit((unsigned char)c) || (c == '-' && cur.empty())) cur += c; else flush(); } flush(); }
        std::string at = atTarget(msg);
        const std::string self = msg.senderId;

        if (sub.empty()) {   // show
            std::string subj = !at.empty() ? at : (!nums.empty() ? std::to_string(nums[0]) : self);
            int favor = getFavor(msg.platform, subj);
            I18n::Args args{{"nick", displayName(msg)}, {"target", personNameOf(msg, subj)}, {"self", botSelfName(msg)},
                 {"favor", std::to_string(favor)}};
            I18n::putFragment(args, "title", i18n_.trFragment(loc, favorTitleKey(favor)));
            return i18n_.tr(loc, subj == self ? "favor.show" : "favor.show_other", args);
        }

        // Master/trusted-only operations.
        const bool perm = isMaster(msg) || senderTrust(msg) >= 4;
        if (!perm) return i18n_.tr(loc, "favor.no_perm");

        if (sub == "grow") {
            std::string subj = !at.empty() ? at : (!nums.empty() ? std::to_string(nums[0]) : self);
            int g = favorGrow(msg.platform, subj);
            if (g < 0) return i18n_.tr(loc, "favor.no_grow", {{"target", personNameOf(msg, subj)}});
            return i18n_.tr(loc, "favor.grew", {{"target", personNameOf(msg, subj)}, {"add", std::to_string(g)},
                {"favor", std::to_string(getFavor(msg.platform, subj))}});
        }
        if (sub == "add") {
            int val = !nums.empty() ? (int)nums[0] : 100;
            std::string subj = !at.empty() ? at : (nums.size() >= 2 ? std::to_string(nums[1]) : self);
            int nf = getFavor(msg.platform, subj) + val;
            setFavorValue(msg.platform, subj, nf);
            return i18n_.tr(loc, "favor.added", {{"target", personNameOf(msg, subj)}, {"add", std::to_string(val)}, {"favor", std::to_string(nf)}});
        }
        if (sub == "set") {
            if (nums.empty()) return i18n_.tr(loc, "favor.value_empty");
            int val = (int)nums[0];
            std::string subj = !at.empty() ? at : (nums.size() >= 2 ? std::to_string(nums[1]) : self);
            setFavorValue(msg.platform, subj, val);
            return i18n_.tr(loc, "favor.set", {{"target", personNameOf(msg, subj)}, {"favor", std::to_string(val)}});
        }
        if (sub == "clr") {
            std::string subj = !at.empty() ? at : (!nums.empty() ? std::to_string(nums[0]) : self);
            setFavorValue(msg.platform, subj, 0);
            return i18n_.tr(loc, "favor.erased", {{"target", personNameOf(msg, subj)}});
        }
        const int favor = getFavor(msg.platform, self);
        I18n::Args args{{"nick", displayName(msg)}, {"self", botSelfName(msg)}, {"favor", std::to_string(favor)}};
        I18n::putFragment(args, "title", i18n_.trFragment(loc, favorTitleKey(favor)));
        return i18n_.tr(loc, "favor.show", args);
    }

    std::string botSelfName(const Message& msg) const {
        if (auto a = adapters_.getAdapter(msg.adapterId)) { std::string n = a->getLoginName(); if (!n.empty()) return n; }
        return i18n_.tr(localeForGroup(msg), "log.bot_name");
    }

    std::string favorRank(Locale loc, const Message& msg) {
        auto* st = db_.getStorage(); if (!st) return i18n_.tr(loc, "favor.rank_empty");
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<PlayerProfileRow>(
                orm::where(orm::c(&PlayerProfileRow::platform) == msg.platform),
                orm::order_by(&PlayerProfileRow::favor).desc(), orm::limit(10));
            std::string list; int i = 0;
            for (auto& r : rows) { if (r.favor == 0) continue; if (i) list += "\n";
                list += std::to_string(++i) + ". " + profileName(r) + "：" + std::to_string(r.favor); }
            if (list.empty()) return i18n_.tr(loc, "favor.rank_empty");
            return i18n_.tr(loc, "favor.rank", {{"self", botSelfName(msg)}, {"list", list}});
        } catch (...) { return i18n_.tr(loc, "favor.rank_empty"); }
    }

    std::string favorGroupRank(Locale loc, const Message& msg) {
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "favor.group_only");
        auto a = adapters_.getAdapter(msg.adapterId);
        if (!a) return i18n_.tr(loc, "favor.rank_empty");
        json members = a->getMembers(msg.targetId);
        if (!members.is_array() || members.empty()) { a->refreshMembers(msg.targetId); return i18n_.tr(loc, "favor.members_pending"); }
        std::vector<std::pair<int, std::string>> scored;   // (favor, uid)
        for (auto& m : members) {
            std::string uid;
            if (m.contains("user_id")) { if (m["user_id"].is_string()) uid = m["user_id"].get<std::string>();
                else if (m["user_id"].is_number()) uid = std::to_string(m["user_id"].get<int64_t>()); }
            if (uid.empty()) continue;
            int f = getFavor(msg.platform, uid);
            if (f != 0) scored.push_back({f, uid});
        }
        std::sort(scored.begin(), scored.end(), [](auto& x, auto& y) { return x.first > y.first; });
        std::string list; int i = 0;
        for (auto& [f, uid] : scored) { if (i >= 10) break; if (i) list += "\n";
            list += std::to_string(++i) + ". " + personNameOf(msg, uid) + "：" + std::to_string(f); }
        if (list.empty()) return i18n_.tr(loc, "favor.rank_empty");
        return i18n_.tr(loc, "favor.rank", {{"self", botSelfName(msg)}, {"list", list}});
    }

    /// Accumulate one check outcome into the user's per-skill .hiy statistics.
    void recordRollStat(const Message& msg, const std::string& skill, SuccessLevel lv) {
        if (msg.senderId.empty()) return;
        auto* st = db_.getStorage();
        if (!st) return;
        std::string sk = CharacterCardStore::canonical(skill);
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<RollStatRow>(
                orm::where(orm::c(&RollStatRow::platform) == msg.platform
                    and orm::c(&RollStatRow::userId) == msg.senderId
                    and orm::c(&RollStatRow::skill) == sk), orm::limit(1));
            RollStatRow r = rows.empty() ? RollStatRow{} : rows.front();
            if (rows.empty()) { r.platform = msg.platform; r.userId = msg.senderId; r.skill = sk; }
            r.total += 1;
            switch (lv) {
                case SuccessLevel::kCritical: r.crit++; break;
                case SuccessLevel::kExtreme:  r.extreme++; break;
                case SuccessLevel::kHard:     r.hard++; break;
                case SuccessLevel::kRegular:  r.regular++; break;
                case SuccessLevel::kFailure:  r.fail++; break;
                case SuccessLevel::kFumble:   r.fumble++; break;
            }
            if (rows.empty()) st->insert(r); else st->update(r);
            recordScopedUsage(msg, 0, 0, "", static_cast<int>(lv));
        } catch (...) {}
    }

    std::string handleHiy(Locale loc, const std::string& args, const Message& msg) {
        const std::string nick = displayName(msg);
        auto* st = db_.getStorage();
        if (!st) return i18n_.tr(loc, "hiy.empty", {{"nick", nick}});
        std::string skill = trim(args);
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<RollStatRow>(
                orm::where(orm::c(&RollStatRow::platform) == msg.platform
                    and orm::c(&RollStatRow::userId) == msg.senderId));
            // Aggregate (no skill arg): sum every skill row for this user.
            // Per-skill (.hiy 侦查): pick the matching row.
            RollStatRow agg{};
            bool found = false;
            std::string want = skill.empty() ? std::string() : CharacterCardStore::canonical(skill);
            for (const auto& r : rows) {
                if (skill.empty()) {
                    agg.total += r.total; agg.crit += r.crit; agg.extreme += r.extreme;
                    agg.hard += r.hard; agg.regular += r.regular; agg.fail += r.fail; agg.fumble += r.fumble;
                    found = true;
                } else if (r.skill == want) { agg = r; found = true; break; }
            }
            if (!found || agg.total == 0) {
                if (skill.empty()) return i18n_.tr(loc, "hiy.empty", {{"nick", nick}});
                return i18n_.tr(loc, "hiy.skill_empty", {{"nick", nick}, {"skill", skill}});
            }
            int success = agg.crit + agg.extreme + agg.hard + agg.regular;
            int rate = agg.total > 0 ? (int)((success * 100.0) / agg.total + 0.5) : 0;
            I18n::Args a = {
                {"nick", nick}, {"skill", skill}, {"total", std::to_string(agg.total)},
                {"crit", std::to_string(agg.crit)}, {"extreme", std::to_string(agg.extreme)},
                {"hard", std::to_string(agg.hard)}, {"regular", std::to_string(agg.regular)},
                {"fail", std::to_string(agg.fail)}, {"fumble", std::to_string(agg.fumble)},
                {"success", std::to_string(success)}, {"rate", std::to_string(rate)}};
            return i18n_.tr(loc, skill.empty() ? "hiy.result" : "hiy.skill_result", a);
        } catch (...) { return i18n_.tr(loc, "hiy.empty", {{"nick", nick}}); }
    }

    /// `卡名:内容`、`卡名的内容`：@p msg 改用发送者自己的这张人物卡，@p text 留下后面的内容。
    bool selectNamedCard(Message& msg, std::string& text) const {
        for (const std::string separator : {":", "：", "的"}) {
            const size_t at = text.find(separator);
            if (at == std::string::npos || at == 0) continue;
            const std::string name = trim(text.substr(0, at));
            if (name.empty() || !cards_.cardExists(msg.senderId, name)) continue;
            text = trim(text.substr(at + separator.size()));
            if (!msg.extra.is_object()) msg.extra = json::object();
            msg.extra["__card"] = name;
            return true;
        }
        return false;
    }

    std::string handleCheck(Locale loc, const Message& message, const std::string& rest,
                            const Message& origin, bool hidden, bool glued) {
        Message msg = message;
        std::string s = trim(rest);

        // Multi-check (海豹): leading "N#" → roll the check N times. e.g. ".ra 3#侦查".
        int multi = 1;
        if (auto hp = s.find('#'); hp != std::string::npos) {
            std::string n = s.substr(0, hp);
            if (isAllDigits(n)) { multi = parseIntOr(n, 1); s = trim(s.substr(hp + 1)); }
        }
        if (multi < 1) multi = 1; if (multi > 10) multi = 10;

        // Bonus/penalty (青果 ".rab侦查"/".ra(b/p)" 海豹 ".ra b 侦查"): leading b/p[count],
        // either attached to the skill ("b侦查") or as its own token ("b" / "b2").
        int bp = 0; char bpType = 0;
        {
            auto [tok, after] = splitCommand(s);
            if (!tok.empty() && (tok[0] == 'b' || tok[0] == 'p' || tok[0] == 'B' || tok[0] == 'P')) {
                size_t k = 1; std::string num;
                while (k < tok.size() && std::isdigit(static_cast<unsigned char>(tok[k]))) num += tok[k++];
                std::string restTok = tok.substr(k);
                // 紧跟中文属性（".rab侦查"）恒可；紧跟 ASCII 字母技能（".rapass23"）仅
                // 黏着形可——最长指令优先解析为 .rap ass 23；".ra pass 23" 仍是检定 pass。
                bool attached = !restTok.empty()
                    && (static_cast<unsigned char>(restTok[0]) >= 0x80
                        || restTok[0] == '('
                        || (glued && std::isalpha(static_cast<unsigned char>(restTok[0]))));
                if (restTok.empty() || attached) {
                    bpType = static_cast<char>(std::tolower(static_cast<unsigned char>(tok[0])));
                    bp = num.empty() ? 1 : parseIntOr(num, 1);
                    if (bp < 1) bp = 1; if (bp > 9) bp = 9;
                    s = attached ? trim(restTok + (after.empty() ? "" : " " + after)) : trim(after);
                }
            }
        }

        // Fixed-outcome preview: ".ra(1)1" evaluates the
        // expression in parentheses as the d100 result, then parses the suffix
        // exactly like ordinary .ra arguments. This lets users preview custom
        // critical/fumble wording without waiting for a random roll.
        std::optional<DiceResult> fixedRoll;
        auto consumeFixedRoll = [&]() -> std::optional<std::string> {
            auto parsed = parseCheckRollOverride(s);
            if (!parsed.present) return std::nullopt;
            if (!isFixedRollPreview(parsed)) return std::nullopt;   // "(力量+敏捷)/2" is skill arithmetic
            if (!parsed.valid) return i18n_.tr(loc, "dice.check.preview_invalid");
            auto result = engine_.roll(parsed.expression);
            if (!result.ok()) return i18n_.tr(loc, "dice.check.preview_invalid");
            if (result.modifiedTotal < 1 || result.modifiedTotal > 100)
                return i18n_.tr(loc, "dice.check.preview_range");
            fixedRoll = std::move(result);
            s = trim(parsed.rest);
            return std::nullopt;
        };
        if (auto error = consumeFixedRoll()) return *error;

        if (atTarget(msg).empty()) selectNamedCard(msg, s);

        // Difficulty prefix ".ra 困难侦查"/".ra 简单侦查"/".ra 自动成功侦查".
        const auto difficulty = legacy_args::takeDifficulty(s);

        // Also accept the difficulty before the fixed result, e.g.
        // ".ra困难(1)50", while keeping the expression-oriented argument order.
        if (!fixedRoll) {
            if (auto error = consumeFixedRoll()) return *error;
        }

        // ".ra <技能> @某人" → check using the @'d player's card (青果/海豹).
        std::string target = atTarget(msg);
        std::string attr, reason, err;
        int rate = 0;
        // 「.ra d50 侦查」「.ra 2d50 60」：用指定的骰子代替 D100 检定。
        std::string checkDice = "1d100";
        if (static const std::regex shape("^\\d{0,3}[dD]\\d{1,5}$"); !bpType && !fixedRoll) {
            auto [first, after] = splitCommand(s);
            if (std::regex_match(first, shape) && (looksLikeSkillSpec(msg, after, target) || isAllDigits(splitCommand(after).first))) {
                checkDice = first;
                s = after;
            }
        }
        // .rad（海豹隐藏功能）: 先 d 一个 d100 当作成功率，再对它做检定。
        // 技能名就是字面 "d"，回复形如 `{nick}的d检定: D100=61/62 成功`。
        if (toLower(splitCommand(s).first) == "d") {
            auto rr = engine_.roll("1d100");
            if (!rr.ok()) return i18n_.tr(loc, "dice.error.roll", {{"error", rr.error}});
            std::string after = trim(splitCommand(s).second);
            // .rad <技能> = .r + .ra 的合并——第一行按 .r 展示掷骰过程，第二行
            // 用**同一个骰值**对技能成功率判定。"d" 后不是技能时保留原行为（整段当 reason）。
            // 「打了3次怪」这类数字后紧跟文字的句子是理由，不是「技能 打了、成功率 3」。
            if (!after.empty() && looksLikeSkillSpec(msg, after, target)) {
                std::string attr2, reason2, err2; int rate2 = 0;
                if (resolveRate(loc, msg, after, attr2, rate2, reason2, err2, target)) {
                    int eff2 = difficulty.apply(rate2);
                    std::string lbl = (target.empty() ? "" : "@" + target + " ") + difficulty.label + attr2;
                    std::string out2 = i18n_.tr(loc, "dice.roll.result",
                        {{"nick", displayName(msg)}, {"res", rr.formattedOutput}});
                    out2 += "\n" + formatCheck(loc, msg, lbl, eff2, reason2, rr.formattedOutput, rr.modifiedTotal,
                        true, "standard", 1, nullptr, difficulty, attr2);
                    if (hidden) { sendPrivate(origin, out2, msg); return i18n_.tr(loc, "dice.check.hidden", {{"nick", displayName(msg)}, {"attr", lbl}}); }
                    return out2;
                }
            }
            rate = rr.modifiedTotal;
            attr = "d";
            reason = after;
        } else if (!resolveRate(loc, msg, s, attr, rate, reason, err, target)) {
            return err;
        }
        int effRate = difficulty.apply(rate);
        std::string forWhom = target.empty() ? "" : "@" + target + " ";   // 标注被检定者
        std::string label = forWhom + difficulty.label + attr +
            (bpType == 'b' ? i18n_.tr(loc, "dice.bp.bonus_label")
           : bpType == 'p' ? i18n_.tr(loc, "dice.bp.penalty_label") : "");  // (奖)/(惩)，随语言切换

        std::string out;
        bool compatibilityPrefix = false;
        for (int i = 0; i < multi; ++i) {
            std::string detail; int val;
            if (bpType) {
                val = rollBonusPenalty(bp, bpType == 'b', loc, detail,
                                       fixedRoll ? fixedRoll->modifiedTotal : 0);
            }
            else if (fixedRoll) { val = fixedRoll->modifiedTotal; detail = fixedRoll->formattedOutput; }
            else { auto r = engine_.roll(checkDice);
                   if (!r.ok()) return i18n_.tr(loc, "dice.error.roll", {{"error", r.error}});
                   val = r.modifiedTotal; detail = r.formattedOutput; }
            if (i) out += "\n";
            out += formatCheck(loc, msg, label, effRate, reason, detail, val, !fixedRoll.has_value(),
                bpType == 'b' ? "bonus" : bpType == 'p' ? "penalty" : "standard", multi, &compatibilityPrefix, difficulty, attr);
        }
        if (hidden) { sendPrivate(origin, out, msg); return i18n_.tr(loc, "dice.check.hidden", {{"nick", displayName(msg)}, {"attr", label}}); }
        return out;
    }

    // ─── .rx 心理学暗骰 (COC) ─────────────────────────────────
    static bool isRxCommand(const std::string& cmd) {
        const auto lc = toLower(cmd);
        return lc == "rx" || lc.starts_with("rx ") || lc.starts_with("rx@")
            || (lc.size() > 2 && lc.starts_with("rx") && std::isdigit(static_cast<unsigned char>(lc[2])));
    }

    // 守秘人对 @ 的调查员做一次隐藏的心理学检定：详细结果（含成功等级与
    // 自定义回执）私聊发给 KP，群里只出一句不剧透的回执。参考原版 rx.lua。
    std::optional<std::string> tryHandleRx(Locale loc, const Message& msg,
                                           const std::string& cmd, const Message& player, const Message& actor) {
        if (!isRxCommand(cmd)) return std::nullopt;
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        std::string rest = trim(cmd.size() > 2 ? cmd.substr(2) : "");

        // 仅限群聊（暗骰需要一个群上下文 + 私聊回 KP）。
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "dice.rx.no_group");
        std::string target = atTarget(msg);
        if (target.empty()) return i18n_.tr(loc, "dice.rx.no_target");

        // 心理学数值：rest 里若给了显式数字则用它，否则读对方卡，默认 10（原版默认）。
        const std::string PSY = "\xe5\xbf\x83\xe7\x90\x86\xe5\xad\xa6";  // 心理学
        int explicitRate = -1;
        { std::istringstream iss(rest); std::string tok;
          while (iss >> tok) { if (isAllDigits(tok)) { explicitRate = parseIntOr(tok, -1); break; } } }
        // 只解析一次目标在本群的绑定，让检定值与两处回执使用同一张卡。
        const auto targetCard = cards_.boundCard(target, cardScope(msg));
        const int rate = explicitRate >= 0 ? explicitRate
            : cards_.getAttrByName(target, targetCard, PSY).value_or(10);

        auto r = engine_.roll("1d100");
        if (!r.ok()) return i18n_.tr(loc, "dice.error.roll", {{"error", r.error}});
        int result = r.modifiedTotal;
        SuccessLevel lv = rollSuccessLevel(result, rate, getCocRule(msg));

        const auto targetName = displayNameRaw(player, targetCard);
        std::string kpName = personName(msg);

        // 私聊给 KP 的详细结果（含成功等级 + 自定义回执）。
        auto args = outcomeArgs(kpName, PSY, "", std::to_string(result), result, rate,
            i18n_.trFragment(loc, levelKey(lv)));
        args.insert({{"target", targetName}, {"gid", msg.targetId}});
        I18n::putFragment(args, "receipt", i18n_.trFragment(loc, rxReceiptKey(lv)));
        sendPrivate(actor, outcomeReply(loc, "psychology", replyGrade(lv), "dice.rx.private", args), player);

        // 群里只出一句不剧透的回执。
        return i18n_.tr(loc, "dice.rx.receipt", {{"nick", kpName}, {"target", targetName}});
    }

    // ─── Bonus / Penalty dice: .rb / .rp (COC7) ──────────────

    /// Roll a d100 with @p n extra tens dice; bonus keeps the lowest tens,
    /// penalty the highest. Faithful to the original RD bonus/penalty logic.
    /// @p detail receives "base[奖励骰/惩罚骰:e1 e2]" for display.
    int rollBonusPenalty(int n, bool bonus, Locale loc, std::string& detail, int fixedBase = 0) {
        int base = fixedBase >= 1 && fixedBase <= 100
            ? fixedBase : engine_.roll("1d100").modifiedTotal;   // 1..100
        int d100 = base;
        std::vector<int> extras;
        for (int i = 0; i < n; ++i) {
            int roll = engine_.roll("1d10").modifiedTotal;          // 1..10
            int tens = (base % 10 == 0) ? roll : roll - 1;
            extras.push_back(tens);
            if (bonus) { if (tens < d100 / 10) d100 = tens * 10 + base % 10; }
            else       { if (tens > d100 / 10) d100 = tens * 10 + base % 10; }
        }
        std::ostringstream ss;
        ss << base << "[" << i18n_.tr(loc, bonus ? "dice.bp.bonus" : "dice.bp.penalty") << ":";
        for (size_t i = 0; i < extras.size(); ++i) { if (i) ss << " "; ss << extras[i]; }
        ss << "]=" << d100;
        detail = ss.str();
        return d100;
    }

    std::optional<std::string> tryHandleBP(Locale loc, const Message& msg, const std::string& cmd) {
        if (cmd.size() < 2) return std::nullopt;
        char c0 = static_cast<char>(std::tolower(static_cast<unsigned char>(cmd[0])));
        char c1 = static_cast<char>(std::tolower(static_cast<unsigned char>(cmd[1])));
        if (c0 != 'r' || (c1 != 'b' && c1 != 'p')) return std::nullopt;
        // don't let ".rp"/".rb" greedily swallow longer ASCII command words such
        // as ".rpmode" (persona). Valid chars right after r[bp] are: end / space / a
        // digit (dice count) / a non-ASCII attribute (.rp侦查). An ASCII letter here means
        // this is a different command — defer so e.g. .rpmode reaches tryHandlePersona.
        if (cmd.size() > 2) {
            unsigned char nx = static_cast<unsigned char>(cmd[2]);
            if (nx < 0x80 && std::isalpha(nx)) return std::nullopt;
        }
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        bool bonus = (c1 == 'b');

        size_t j = 2;
        std::string cntStr;
        while (j < cmd.size() && std::isdigit(static_cast<unsigned char>(cmd[j]))) cntStr += cmd[j++];
        int n = cntStr.empty() ? 1 : parseIntOr(cntStr, 1);
        if (n < 1) n = 1; if (n > 9) n = 9;   // COC caps at 9 bonus/penalty dice

        std::string rest = trim(cmd.substr(j));
        const std::string nick = displayName(msg);

        if (rest.empty()) {
            // Plain bonus/penalty roll, no check.
            std::string detail;
            rollBonusPenalty(n, bonus, loc, detail);
            return i18n_.tr(loc, "dice.roll.result", {{"nick", nick}, {"res", detail}});
        }
        std::string attr, reason, err;
        int rate = 0;
        if (!resolveRate(loc, msg, rest, attr, rate, reason, err)) return err;
        if (coc7rRule(msg, "sanity") && CharacterCardStore::canonical(profileAttribute(msg,attr))=="理智") return coc7rText(loc,"sc_usage");
        std::string detail;
        int result = rollBonusPenalty(n, bonus, loc, detail);
        return formatCheck(loc, msg, attr, rate, reason, detail, result, true, bonus ? "bonus" : "penalty");
    }

    // ─── Persona switching: .rpmode ─────────────────────
    // .rpmode is an independent command — no conflict with .rp (COC7 penalty dice).
    // Permissions: show/list/info = everyone; set/off/default/inherit = group
    // admin/inviter in groups and the current user in private; create/copy/del
    // = Master only. A private selection is personal and must never mutate the
    // process-wide persona.

    std::optional<std::string> tryHandlePersona(Locale loc, const Message& msg,
                                                 const std::string& cmd) {
        if (cmd.size() < 6) return std::nullopt;
        std::string prefix = toLower(cmd.substr(0, 6));
        if (prefix != "rpmode") return std::nullopt;
        if (cmd.size() > 6 && cmd[6] != ' ' && cmd[6] != '\t') return std::nullopt;

        std::string rest = trim(cmd.substr(6));
        // Extract subcommand (first word)
        std::string subcmd;
        std::string args;
        size_t spacePos = rest.find(' ');
        if (spacePos == std::string::npos) {
            subcmd = toLower(rest);
        } else {
            subcmd = toLower(rest.substr(0, spacePos));
            args = trim(rest.substr(spacePos + 1));
        }

        if (!personaMgr_) return std::nullopt;

        const bool isGroupAdmin = msg.type == MessageType::kPrivate || senderIsGroupAdmin(msg);
        const bool isMasterUser = isMaster(msg);

        // .rpmode (no args) → show current persona
        if (subcmd.empty()) return handlePersonaShow(loc, msg);
        if (subcmd == "list")    return handlePersonaList(loc, msg);
        if (subcmd == "info")    return handlePersonaInfo(loc, msg, args);
        if (subcmd == "set") {
            if (!isGroupAdmin) return i18n_.tr(loc, "persona.no_perm_admin");
            return handlePersonaSet(loc, msg, args);
        }
        if (subcmd == "off") {
            if (!isGroupAdmin) return i18n_.tr(loc, "persona.no_perm_admin");
            return handlePersonaOff(loc, msg);
        }
        if (subcmd == "default" || subcmd == "inherit") {
            if (!isGroupAdmin) return i18n_.tr(loc, "persona.no_perm_admin");
            return handlePersonaInherit(loc, msg);
        }
        if (subcmd == "create") {
            if (!isMasterUser) return i18n_.tr(loc, "persona.no_perm_master");
            return handlePersonaCreate(loc, msg, args);
        }
        if (subcmd == "copy") {
            if (!isMasterUser) return i18n_.tr(loc, "persona.no_perm_master");
            return handlePersonaCopy(loc, msg, args);
        }
        if (subcmd == "del") {
            if (!isMasterUser) return i18n_.tr(loc, "persona.no_perm_master");
            return handlePersonaDel(loc, msg, args);
        }
        return std::nullopt;
    }

    static std::string personalPersonaKey(const Message& msg) {
        return "persona:" + msg.platform + ":" + msg.adapterId;
    }

    std::optional<int> explicitPersonaFor(const Message& msg) const {
        if (!personaMgr_) return std::nullopt;
        if (msg.type == MessageType::kPrivate) {
            const std::string personal = getUserSetting(msg, personalPersonaKey(msg));
            if (!personal.empty()) {
                const int selected = parseIntOr(personal, -1);
                if (selected == 0) return 0;
                if (selected > 0 && personaMgr_->getTemplateById(selected).id > 0
                    && personaMgr_->userCanSelectPersona(msg.adapterId, selected)) return selected;
            }
        } else if (!msg.targetId.empty()
                   && personaMgr_->hasGroupPersonaOverride(msg.targetId, msg.platform)) {
            return personaMgr_->getActivePersona(msg.targetId, msg.platform);
        }
        if (auto adapterPersona = personaMgr_->adapterDefaultPersona(msg.adapterId))
            return *adapterPersona;
        return std::nullopt;
    }

    int activePersonaFor(const Message& msg, bool draw = false) const {
        if (!personaMgr_) return i18n_.getActivePersonaId();
        if (auto fixed = explicitPersonaFor(msg)) return *fixed;
        return draw ? personaMgr_->chooseGlobalPersona() : personaMgr_->getActivePersona("", msg.platform);
    }

    bool personaVisibleTo(const Message& msg, int personaId) const {
        return isMaster(msg) || personaMgr_->userCanSelectPersona(msg.adapterId, personaId);
    }

    std::optional<std::string> handlePersonaShow(Locale loc, const Message& msg) {
        if (!explicitPersonaFor(msg) && !personaMgr_->getPersonaPool().empty())
            return i18n_.tr(loc, "persona.current", {{"name", i18n_.tr(loc, "persona.random_name")}});
        int activeId = activePersonaFor(msg);
        if (activeId <= 0) {
            return i18n_.tr(loc, "persona.current", {{"name", i18n_.tr(loc, "persona.default_name")}});
        }
        auto tmpl = personaMgr_->getTemplateById(activeId);
        if (tmpl.id <= 0) {
            return i18n_.tr(loc, "persona.current", {{"name", i18n_.tr(loc, "persona.default_name")}});
        }
        int entryCount = personaMgr_->getEntryCount(activeId);
        std::string result = i18n_.tr(loc, "persona.current", {{"name", tmpl.name}});
        result += "\n" + i18n_.tr(loc, "persona.entry_count", {{"count", std::to_string(entryCount)}});
        return result;
    }

    std::optional<std::string> handlePersonaList(Locale loc, const Message& msg) {
        auto templates = personaMgr_->listTemplates();
        bool any = false;
        for (const auto& t : templates) if (personaVisibleTo(msg, t.id)) { any = true; break; }
        if (!any) {
            return i18n_.tr(loc, "persona.no_personas");
        }
        std::string list;
        for (const auto& t : templates) {
            if (!personaVisibleTo(msg, t.id)) continue;
            list += "• " + t.name;
            if (t.isBuiltin) list += "（内置）";
            if (!t.description.empty()) list += " — " + t.description;
            list += "\n";
        }
        return i18n_.tr(loc, "persona.list", {{"list", list}});
    }

    std::optional<std::string> handlePersonaInfo(Locale loc, const Message& msg,
                                                  const std::string& name) {
        if (name.empty()) return i18n_.tr(loc, "persona.name_empty");
        auto tmpl = personaMgr_->getTemplateByName(name);
        if (tmpl.id <= 0 || !personaVisibleTo(msg, tmpl.id))
            return i18n_.tr(loc, "persona.not_found", {{"name", name}});
        int entryCount = personaMgr_->getEntryCount(tmpl.id);
        std::string result = i18n_.tr(loc, "persona.info_name", {{"name", tmpl.name}});
        result += "\n" + (tmpl.description.empty() ? "（无描述）" : tmpl.description);
        result += "\n" + i18n_.tr(loc, "persona.entry_count", {{"count", std::to_string(entryCount)}});
        if (tmpl.isBuiltin) result += "\n（内置人格）";
        return result;
    }

    std::optional<std::string> handlePersonaSet(Locale loc, const Message& msg,
                                                 const std::string& name) {
        if (name.empty()) return i18n_.tr(loc, "persona.name_empty");
        auto tmpl = personaMgr_->getTemplateByName(name);
        if (tmpl.id <= 0 || !personaVisibleTo(msg, tmpl.id))
            return i18n_.tr(loc, "persona.not_found", {{"name", name}});
        if (msg.type == MessageType::kPrivate) {
            setUserSetting(msg, personalPersonaKey(msg), std::to_string(tmpl.id));
            auto changedPersonaScope = i18n_.scopedPersona(tmpl.id);
            return i18n_.tr(loc, "persona.set", {{"name", tmpl.name}});
        }
        std::string groupId =
            (msg.type == MessageType::kGroup || msg.type == MessageType::kChannel)
                ? msg.targetId : std::string();
        if (!personaMgr_->setActivePersona(tmpl.id, groupId, msg.platform))
            return i18n_.tr(loc, "persona.switch_fail");
        auto changedPersonaScope = i18n_.scopedPersona(
            personaMgr_->getActivePersona(groupId, msg.platform));
        return i18n_.tr(loc, "persona.set", {{"name", tmpl.name}});
    }

    std::optional<std::string> handlePersonaOff(Locale loc, const Message& msg) {
        if (!personaVisibleTo(msg, 0)) return i18n_.tr(loc, "persona.not_available");
        if (msg.type == MessageType::kPrivate) {
            setUserSetting(msg, personalPersonaKey(msg), "0");
            auto changedPersonaScope = i18n_.scopedPersona(0);
            return i18n_.tr(loc, "persona.off");
        }
        std::string groupId =
            (msg.type == MessageType::kGroup || msg.type == MessageType::kChannel)
                ? msg.targetId : std::string();
        if (!personaMgr_->setActivePersona(0, groupId, msg.platform))
            return i18n_.tr(loc, "persona.switch_fail");
        auto changedPersonaScope = i18n_.scopedPersona(0);
        return i18n_.tr(loc, "persona.off");
    }

    std::optional<std::string> handlePersonaInherit(Locale loc, const Message& msg) {
        std::string groupId =
            (msg.type == MessageType::kGroup || msg.type == MessageType::kChannel)
                ? msg.targetId : std::string();
        if (groupId.empty()) {
            clearUserSetting(msg, personalPersonaKey(msg));
        } else {
            if (!personaMgr_->clearGroupPersona(groupId, msg.platform))
                return i18n_.tr(loc, "persona.switch_fail");
        }

        const int activeId = activePersonaFor(msg, true);
        auto changedPersonaScope = i18n_.scopedPersona(activeId);
        std::string name = i18n_.tr(loc, "persona.default_name");
        if (!explicitPersonaFor(msg) && !personaMgr_->getPersonaPool().empty())
            name = i18n_.tr(loc, "persona.random_name");
        else if (activeId > 0) {
            auto tmpl = personaMgr_->getTemplateById(activeId);
            if (tmpl.id > 0) name = tmpl.name;
        }
        return i18n_.tr(loc, "persona.inherit", {{"name", name}});
    }

    std::optional<std::string> handlePersonaCreate(Locale loc, const Message& /*msg*/,
                                                    const std::string& name) {
        if (name.empty()) return i18n_.tr(loc, "persona.name_empty");
        // Check for duplicate
        auto existing = personaMgr_->getTemplateByName(name);
        if (existing.id > 0) return i18n_.tr(loc, "persona.name_exists", {{"name", name}});
        int newId = personaMgr_->createTemplate(name, "");
        if (newId < 0) return i18n_.tr(loc, "persona.create_fail");
        return i18n_.tr(loc, "persona.created", {{"name", name}});
    }

    std::optional<std::string> handlePersonaCopy(Locale loc, const Message& /*msg*/,
                                                  const std::string& args) {
        // Parse "src dst"
        size_t spacePos = args.find(' ');
        if (spacePos == std::string::npos) return i18n_.tr(loc, "persona.copy_usage");
        std::string srcName = trim(args.substr(0, spacePos));
        std::string dstName = trim(args.substr(spacePos + 1));
        if (srcName.empty() || dstName.empty()) return i18n_.tr(loc, "persona.copy_usage");
        auto src = personaMgr_->getTemplateByName(srcName);
        if (src.id <= 0) return i18n_.tr(loc, "persona.not_found", {{"name", srcName}});
        auto existing = personaMgr_->getTemplateByName(dstName);
        if (existing.id > 0) return i18n_.tr(loc, "persona.name_exists", {{"name", dstName}});
        int newId = personaMgr_->copyTemplate(src.id, dstName);
        if (newId < 0) return i18n_.tr(loc, "persona.copy_fail");
        return i18n_.tr(loc, "persona.copied", {{"src", srcName}, {"dst", dstName}});
    }

    std::optional<std::string> handlePersonaDel(Locale loc, const Message& /*msg*/,
                                                 const std::string& name) {
        if (name.empty()) return i18n_.tr(loc, "persona.name_empty");
        auto tmpl = personaMgr_->getTemplateByName(name);
        if (tmpl.id <= 0) return i18n_.tr(loc, "persona.not_found", {{"name", name}});
        if (tmpl.isBuiltin) return i18n_.tr(loc, "persona.builtin_no_del");
        if (!personaMgr_->deleteTemplate(tmpl.id))
            return i18n_.tr(loc, "persona.del_fail");
        return i18n_.tr(loc, "persona.deleted", {{"name", name}});
    }

    #include "coc7r_commands.inc"

    // ─── Generators: .coc (investigator) / .dnd (ability scores) ────

    std::optional<std::string> tryHandleGen(Locale loc, const Message& msg,
                                            const std::string& cmd) {
        std::string lc = toLower(cmd);
        if (lc.rfind("coc", 0) == 0) {
            if (!groupFeatureEnabled(msg, "roll")) return std::string();
            std::string rest = trim(cmd.substr(3));
            if (coc7rRule(msg, "creation") && (rest.empty() || (isAllDigits(rest) && rest.front()!='6' && rest.front()!='7') || rest == "d" || rest == "s"))
                return coc7rGenerate(loc, msg, isAllDigits(rest) ? clampCount(parseIntOr(rest, 1)) : 1);
            bool edition6 = false, detailed = false;
            // Dice! spellings: coc/coc7, coc6, cocd/coc7d/coc6d.  The historical
            // trailing "s" marker only affected column spacing and is accepted.
            while (!rest.empty()) {
                const char marker = static_cast<char>(std::tolower(static_cast<unsigned char>(rest[0])));
                if (marker == '6') edition6 = true;
                else if (marker == '7') edition6 = false;
                else if (marker == 'd') detailed = true;
                else if (marker != 's') break;
                rest = trim(rest.substr(1));
            }
            const int count = clampCount(parseIntOr(rest, 1));
            if (detailed) return handleCOCDetailed(loc, msg, count, edition6);
            return edition6 ? handleCOC6(loc, msg, count) : handleCOC(loc, msg, count);
        }
        if (lc.rfind("dnd", 0) == 0) {
            if (!groupFeatureEnabled(msg, "roll")) return std::string();
            std::string rest = trim(cmd.substr(3));
            const bool named = !rest.empty() && (rest[0] == 'x' || rest[0] == 'X');   // .dndx：依次对应六项属性
            if (named) rest = trim(rest.substr(1));
            return handleDND(loc, msg, clampCount(parseIntOr(rest, 1)), named);
        }
        return std::nullopt;
    }

    static int clampCount(int n) { return n < 1 ? 1 : (n > 10 ? 10 : n); }

    std::string handleCOC(Locale loc, const Message& msg, int count) {
        // 9 attributes, each rolled then ×5 (original COC7 table).
        static const char* attrKeys[9] = {
            "dice.coc.attr.str", "dice.coc.attr.con", "dice.coc.attr.siz",
            "dice.coc.attr.dex", "dice.coc.attr.app", "dice.coc.attr.int",
            "dice.coc.attr.pow", "dice.coc.attr.edu", "dice.coc.attr.luck"
        };
        static const char* attrRolls[9] = {
            "3d6", "3d6", "2d6+6", "3d6", "3d6", "2d6+6", "3d6", "2d6+6", "3d6"
        };
        std::vector<std::string> blocks;
        for (int c = 0; c < count; ++c) {
            std::ostringstream b;
            int allTotal = 0, luck = 0;
            for (int i = 0; i < 9; ++i) {
                int v = engine_.roll(attrRolls[i]).modifiedTotal * 5;
                b << i18n_.tr(loc, attrKeys[i]) << ":" << v << " ";
                allTotal += v;
                if (i == 8) luck = v;
            }
            b << i18n_.tr(loc, "dice.coc.total")
              << ":" << (allTotal - luck) << "/" << allTotal;
            blocks.push_back(b.str());
        }
        offerForward(msg, blocks);   // #6 多张车卡 → 合并转发（每张一个气泡）
        std::ostringstream res;
        for (auto& b : blocks) res << "\n" << b;
        const std::string nick = displayName(msg);
        return i18n_.tr(loc, "dice.coc.build", {{"nick", nick}, {"res", res.str()}});
    }
    std::string handleCOC6(Locale loc, const Message& msg, int count) {
        static const char* attrKeys[8] = {
            "dice.coc.attr.str", "dice.coc.attr.con", "dice.coc.attr.siz",
            "dice.coc.attr.dex", "dice.coc.attr.app", "dice.coc.attr.int",
            "dice.coc.attr.pow", "dice.coc.attr.edu"
        };
        static const char* attrRolls[8] = {
            "3d6", "3d6", "2d6+6", "3d6", "3d6", "2d6+6", "3d6", "3d6+3"
        };
        std::vector<std::string> blocks;
        for (int c = 0; c < count; ++c) {
            std::ostringstream b;
            int total = 0;
            for (int i = 0; i < 8; ++i) {
                const int value = engine_.roll(attrRolls[i]).modifiedTotal;
                b << i18n_.tr(loc, attrKeys[i]) << ":" << value << " ";
                total += value;
            }
            const int asset = engine_.roll("1d10").modifiedTotal;
            b << i18n_.tr(loc, "dice.coc.total") << ":" << total << " "
              << i18n_.tr(loc, "dice.coc.asset") << ":" << asset;
            blocks.push_back(b.str());
        }
        offerForward(msg, blocks);
        std::ostringstream res;
        for (const auto& block : blocks) res << "\n" << block;
        return i18n_.tr(loc, "dice.coc.build",
                        {{"nick", displayName(msg)}, {"res", res.str()}});
    }

    std::string handleCOCDetailed(Locale loc, const Message& msg, int count, bool edition6) {
        static const char* attrKeys[9] = {
            "dice.coc.attr.str", "dice.coc.attr.con", "dice.coc.attr.siz",
            "dice.coc.attr.dex", "dice.coc.attr.app", "dice.coc.attr.int",
            "dice.coc.attr.pow", "dice.coc.attr.edu", "dice.coc.attr.luck"
        };
        static const char* rolls7[9] = {
            "3d6", "3d6", "2d6+6", "3d6", "3d6", "2d6+6", "3d6", "2d6+6", "3d6"
        };
        static const char* rolls6[8] = {
            "3d6", "3d6", "2d6+6", "3d6", "3d6", "2d6+6", "3d6", "3d6+3"
        };
        std::vector<std::string> blocks;
        for (int c = 0; c < count; ++c) {
            std::ostringstream b;
            if (!edition6) {
                std::array<int, 9> value{};
                int total = 0;
                for (int i = 0; i < 9; ++i) {
                    value[i] = engine_.roll(rolls7[i]).modifiedTotal * 5;
                    b << i18n_.tr(loc, attrKeys[i]) << "=" << rolls7[i] << "*5="
                      << value[i];
                    if (i < 8) b << "/" << value[i] / 2 << "/" << value[i] / 5;
                    b << "\n";
                    total += value[i];
                }
                const int sum = value[0] + value[2];
                std::string db; int build = 0;
                if (sum <= 64) { db = "-2"; build = -2; }
                else if (sum <= 84) { db = "-1"; build = -1; }
                else if (sum <= 124) { db = "0"; build = 0; }
                else if (sum <= 164) { db = "1D4"; build = 1; }
                else { db = "1D6"; build = 2; }
                const int mov = (value[3] < value[2] && value[0] < value[2]) ? 7
                              : (value[3] > value[2] && value[0] > value[2]) ? 9 : 8;
                b << i18n_.tr(loc, "dice.coc.total") << ":" << (total - value[8])
                  << "/" << total
                  << "\nSAN=POW=" << value[6]
                  << "\nHP=(SIZ+CON)/10=" << (value[2] + value[1]) / 10
                  << "\nMP=POW/5=" << value[6] / 5
                  << "\nDB=" << db
                  << "\nBUILD=" << build
                  << "\nMOV=" << mov;
            } else {
                std::array<int, 8> value{};
                int total = 0;
                for (int i = 0; i < 8; ++i) {
                    value[i] = engine_.roll(rolls6[i]).modifiedTotal;
                    b << i18n_.tr(loc, attrKeys[i]) << "=" << rolls6[i] << "="
                      << value[i] << "\n";
                    total += value[i];
                }
                const int asset = engine_.roll("1d10").modifiedTotal;
                const int sum = value[0] + value[2];
                std::string db;
                if (sum <= 12) db = "-1D6";
                else if (sum <= 16) db = "-1D4";
                else if (sum <= 24) db = "0";
                else if (sum <= 32) db = "1D4";
                else db = "1D6";
                b << i18n_.tr(loc, "dice.coc.total") << ":" << total
                  << "\nSAN=POW*5=" << value[6] * 5
                  << "\nIDEA=INT*5=" << value[5] * 5
                  << "\nLUCK=POW*5=" << value[6] * 5
                  << "\nKNOW=EDU*5=" << value[7] * 5
                  << "\nHP=(CON+SIZ)/2=" << (value[1] + value[2] + 1) / 2
                  << "\nMP=POW=" << value[6]
                  << "\nDB=" << db
                  << "\n" << i18n_.tr(loc, "dice.coc.asset") << "=1D10=" << asset;
            }
            blocks.push_back(b.str());
        }
        offerForward(msg, blocks);
        std::ostringstream res;
        for (const auto& block : blocks) res << "\n" << block;
        return i18n_.tr(loc, "dice.coc.build",
                        {{"nick", displayName(msg)}, {"res", res.str()}});
    }

    std::string handleDND(Locale loc, const Message& msg, int count, bool named = false) {
        std::vector<std::string> blocks;
        for (int c = 0; c < count; ++c) {
            std::ostringstream b;
            std::vector<int> scores;
            int allTotal = 0;
            for (int i = 0; i < 6; ++i) {
                // 4d6 keep highest 3.
                auto r = engine_.roll("4d6");
                std::vector<int> dice = r.individualResults;
                std::sort(dice.begin(), dice.end(), std::greater<int>());
                int s = 0;
                for (size_t k = 0; k < dice.size() && k < 3; ++k) s += dice[k];
                scores.push_back(s);
                allTotal += s;
            }
            static const char* const abilities[] = {"力量:", "体质:", "敏捷:", "智力:", "感知:", "魅力:"};
            if (!named) std::sort(scores.begin(), scores.end(), std::greater<int>());
            for (size_t i = 0; i < scores.size(); ++i) {
                if (i > 0) b << (named ? " " : " /");
                b << (named ? abilities[i] : "") << scores[i];
            }
            b << " " << i18n_.tr(loc, "dice.dnd.total") << allTotal;
            blocks.push_back(b.str());
        }
        offerForward(msg, blocks);   // #6 多组属性 → 合并转发（每组一个气泡）
        std::ostringstream res;
        for (auto& b : blocks) res << "\n" << b;
        const std::string nick = displayName(msg);
        return i18n_.tr(loc, named ? "dice.dnd.build_named" : "dice.dnd.build", {{"nick", nick}, {"res", res.str()}});
    }

    // #6：若开了合并转发开关、且这是群消息且结果不止一条，把每条结果登记为一个
    // 转发气泡（#1/#2…前缀便于区分）。main.cpp 取走后以 send_group_forward_msg 发出。
    void offerForward(const Message& msg, const std::vector<std::string>& blocks) {
        if (blocks.size() < 2 || msg.type == MessageType::kPrivate || !forwardEnabled()) return;
        std::vector<std::string> nodes;
        nodes.reserve(blocks.size());
        for (size_t k = 0; k < blocks.size(); ++k)
            nodes.push_back("#" + std::to_string(k + 1) + " " + blocks[k]);
        setForwardNodes(std::move(nodes));
    }

    /// Card scope: per group for group/channel messages, personal ("") in private.
    /// `.st 卡名::…`, `.ra 卡名:技能` select one of the sender's cards for that message only.
    static std::string cardScope(const Message& msg) {
        if (msg.extra.is_object())
            if (const auto it = msg.extra.find("__card"); it != msg.extra.end() && it->is_string())
                return CharacterCardStore::namedScope(it->get<std::string>());
        return msg.type == MessageType::kPrivate ? std::string("") : msg.targetId;
    }

    // ─── DND5e: spell slots / cast / long rest / death saves ─────
    // Backed by reserved card attributes (no new table): spell-slot ring i (1-9)
    // current="ss{i}" max="ssmax{i}"; death-save counters="dssuccess"/"dsfail".
    // hp uses the canonical "生命值"; max uses "hpmax". All support 代骰 (the
    // dispatcher passes the perspective message, so they act on the @'d card).

    /// Parse a spell ring spec: "3环" / "lv3" / "3" → 1..9, else -1.
    static int parseRing(const std::string& tok) {
        std::string t = trim(tok);
        const std::string huan = "\xe7\x8e\xaf";   // 环
        if (t.size() > huan.size() && t.compare(t.size() - huan.size(), huan.size(), huan) == 0)
            t = t.substr(0, t.size() - huan.size());
        std::string lt = toLower(t);
        if (lt.rfind("lv", 0) == 0) t = t.substr(2);
        int r = parseIntOr(trim(t), -1);
        return (r >= 1 && r <= 9) ? r : -1;
    }

    std::string slotSummary(const std::string& user, const std::string& group) const {
        std::ostringstream s; bool any = false;
        const bool visual = I18n::outboundPresentationStyle() == PresentationStyle::kVisual;
        for (int i = 1; i <= 9; ++i) {
            auto mx = const_cast<CharacterCardStore&>(cards_).getAttr(user, group, "ssmax" + std::to_string(i));
            if (!mx || *mx <= 0) continue;
            auto cur = const_cast<CharacterCardStore&>(cards_).getAttr(user, group, "ss" + std::to_string(i));
            if (any) s << (visual ? "\n" : ", ");
            if (visual)
                s << "[[bar:" << i << "\xe7\x8e\xaf|" << (cur ? *cur : 0) << "|" << *mx << "]]";
            else
                s << i << "\xe7\x8e\xaf:" << (cur ? *cur : 0) << "/" << *mx;   // N环:cur/max
            any = true;
        }
        return any ? s.str() : std::string();
    }

    std::optional<std::string> tryHandleDnd(Locale loc, const Message& msg, const std::string& cmd) {
        auto [word, args] = splitCommand(cmd);
        std::string w = toLower(word);
        if (w == "ss")   return handleSpellSlots(loc, msg, args);
        if (w == "cast") return handleCast(loc, msg, args);
        if (w == "longrest" || word == "\xe9\x95\xbf\xe4\xbc\x91")   // 长休
            return handleLongRest(loc, msg);
        if (w == "ds" || word == "\xe6\xad\xbb\xe4\xba\xa1\xe8\xb1\x81\xe5\x85\x8d")  // 死亡豁免
            return handleDeathSave(loc, msg, args);
        return std::nullopt;
    }

    std::string handleSpellSlots(Locale loc, const Message& msg, const std::string& args) {
        const std::string user = msg.senderId, group = cardScope(msg), nick = displayName(msg);
        std::string a = trim(args), la = toLower(a);

        if (a.empty()) {
            std::string sum = slotSummary(user, group);
            return sum.empty() ? i18n_.tr(loc, "dnd.ss.empty", {{"nick", nick}})
                               : i18n_.tr(loc, "dnd.ss.show", {{"nick", nick}, {"detail", sum}});
        }
        if (la == "clr" || la == "clear") {
            for (int i = 1; i <= 9; ++i) { cards_.eraseAttr(user, group, "ss" + std::to_string(i));
                cards_.eraseAttr(user, group, "ssmax" + std::to_string(i)); }
            return i18n_.tr(loc, "dnd.ss.cleared", {{"nick", nick}});
        }
        if (la == "rest") {
            for (int i = 1; i <= 9; ++i) {
                auto mx = cards_.getAttr(user, group, "ssmax" + std::to_string(i));
                if (mx) cards_.setAttr(user, group, "ss" + std::to_string(i), *mx);
            }
            return i18n_.tr(loc, "dnd.ss.rested", {{"nick", nick}});
        }
        if (la.rfind("init", 0) == 0) {
            std::istringstream iss(trim(a.substr(4)));
            int v, i = 1; bool any = false;
            while ((iss >> v) && i <= 9) { if (v < 0) v = 0;
                cards_.setAttr(user, group, "ssmax" + std::to_string(i), v);
                cards_.setAttr(user, group, "ss" + std::to_string(i), v); ++i; any = true; }
            if (!any) return i18n_.tr(loc, "dnd.ss.usage");
            return i18n_.tr(loc, "dnd.ss.set", {{"nick", nick}, {"detail", slotSummary(user, group)}});
        }
        if (la.rfind("set", 0) == 0) {
            // ".ss set 2环 4" (one pair; multiple pairs comma-separated also work).
            std::string body = trim(a.substr(3)); bool any = false;
            std::string seg;
            std::istringstream parts(body);
            // split on commas first, then whitespace within each piece
            std::string piece;
            auto handlePair = [&](const std::string& p) {
                std::istringstream ps(trim(p)); std::string rs; int val;
                if (!(ps >> rs)) return; if (!(ps >> val)) return;
                int ring = parseRing(rs); if (ring < 0 || val < 0) return;
                cards_.setAttr(user, group, "ssmax" + std::to_string(ring), val);
                cards_.setAttr(user, group, "ss" + std::to_string(ring), val); any = true;
            };
            size_t pos = 0;
            while (pos <= body.size()) {
                size_t comma = body.find_first_of(",\xef\xbc\x8c", pos);   // ,/，
                handlePair(body.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos));
                if (comma == std::string::npos) break;
                pos = comma + (body[comma] == ',' ? 1 : 3);
            }
            if (!any) return i18n_.tr(loc, "dnd.ss.usage");
            return i18n_.tr(loc, "dnd.ss.set", {{"nick", nick}, {"detail", slotSummary(user, group)}});
        }
        // ".ss 3环 +1" / ".ss lv3 -1": ring then signed delta.
        {
            auto [rtok, dtok] = splitCommand(a);
            int ring = parseRing(rtok);
            std::string d = trim(dtok);
            if (ring >= 1 && !d.empty() && (d[0] == '+' || d[0] == '-')) {
                auto mx = cards_.getAttr(user, group, "ssmax" + std::to_string(ring));
                if (!mx || *mx <= 0) return i18n_.tr(loc, "dnd.ss.no_ring", {{"ring", std::to_string(ring)}});
                int delta = parseIntOr(d, 0);
                int cur = cards_.getAttr(user, group, "ss" + std::to_string(ring)).value_or(0) + delta;
                if (cur < 0) cur = 0; if (cur > *mx) cur = *mx;
                cards_.setAttr(user, group, "ss" + std::to_string(ring), cur);
                return i18n_.tr(loc, "dnd.ss.changed",
                    {{"nick", nick}, {"ring", std::to_string(ring)}, {"cur", std::to_string(cur)}, {"max", std::to_string(*mx)}});
            }
        }
        return i18n_.tr(loc, "dnd.ss.usage");
    }

    std::string handleCast(Locale loc, const Message& msg, const std::string& args) {
        const std::string user = msg.senderId, group = cardScope(msg), nick = displayName(msg);
        std::istringstream iss(trim(args));
        std::string rtok; int n = 1;
        if (!(iss >> rtok)) return i18n_.tr(loc, "dnd.cast.usage");
        int ring = parseRing(rtok);
        if (ring < 0) return i18n_.tr(loc, "dnd.cast.usage");
        if (!(iss >> n)) n = 1; if (n < 1) n = 1;
        auto mx = cards_.getAttr(user, group, "ssmax" + std::to_string(ring));
        if (!mx || *mx <= 0) return i18n_.tr(loc, "dnd.ss.no_ring", {{"ring", std::to_string(ring)}});
        int cur = cards_.getAttr(user, group, "ss" + std::to_string(ring)).value_or(0);
        if (cur < n) return i18n_.tr(loc, "dnd.cast.empty", {{"nick", nick}, {"ring", std::to_string(ring)}});
        cur -= n;
        cards_.setAttr(user, group, "ss" + std::to_string(ring), cur);
        return i18n_.tr(loc, "dnd.ss.changed",
            {{"nick", nick}, {"ring", std::to_string(ring)}, {"cur", std::to_string(cur)}, {"max", std::to_string(*mx)}});
    }

    std::string handleLongRest(Locale loc, const Message& msg) {
        const std::string user = msg.senderId, group = cardScope(msg), nick = displayName(msg);
        auto hpmax = cards_.getAttr(user, group, "hpmax");
        if (!hpmax) return i18n_.tr(loc, "dnd.longrest.no_hpmax", {{"nick", nick}});
        cards_.setAttr(user, group, "hp", *hpmax);
        for (int i = 1; i <= 9; ++i) {
            auto mx = cards_.getAttr(user, group, "ssmax" + std::to_string(i));
            if (mx) cards_.setAttr(user, group, "ss" + std::to_string(i), *mx);
        }
        cards_.eraseAttr(user, group, "dssuccess");
        cards_.eraseAttr(user, group, "dsfail");
        return i18n_.tr(loc, "dnd.longrest.done", {{"nick", nick}, {"hp", std::to_string(*hpmax)}});
    }

    std::string handleDeathSave(Locale loc, const Message& msg, const std::string& args) {
        const std::string user = msg.senderId, group = cardScope(msg), nick = displayName(msg);
        std::string a = trim(args), la = toLower(a);

        if (la == "stat") {
            int s = cards_.getAttr(user, group, "dssuccess").value_or(0);
            int f = cards_.getAttr(user, group, "dsfail").value_or(0);
            return i18n_.tr(loc, "dnd.ds.stat", {{"nick", nick}, {"s", std::to_string(s)}, {"f", std::to_string(f)}});
        }
        // ".ds 成功±N" / ".ds s±N" / ".ds f±N" (manual adjust).
        {
            const std::string suc = "\xe6\x88\x90\xe5\x8a\x9f", fai = "\xe5\xa4\xb1\xe8\xb4\xa5";  // 成功/失败(简)
            const std::string fai2 = "\xe5\xa4\xb1\xe6\x95\x97";  // 失敗(繁)
            auto adjustKey = [&](const std::string& key) -> std::optional<std::string> {
                size_t pm = a.find_first_of("+-");
                if (pm == std::string::npos) return std::nullopt;
                int delta = parseIntOr(a.substr(pm), 0);
                int v = cards_.getAttr(user, group, key).value_or(0) + delta;
                if (v < 0) v = 0;
                cards_.setAttr(user, group, key, v);
                return i18n_.tr(loc, "dnd.ds.stat",
                    {{"nick", nick},
                     {"s", std::to_string(cards_.getAttr(user, group, "dssuccess").value_or(0))},
                     {"f", std::to_string(cards_.getAttr(user, group, "dsfail").value_or(0))}});
            };
            if (la.rfind("s", 0) == 0 || a.rfind(suc, 0) == 0) { if (auto r = adjustKey("dssuccess")) return *r; }
            if (la.rfind("f", 0) == 0 || a.rfind(fai, 0) == 0 || a.rfind(fai2, 0) == 0) { if (auto r = adjustKey("dsfail")) return *r; }
        }

        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        // Actual death-saving throw — HP must be 0.
        int hp = cards_.getAttr(user, group, "hp").value_or(-1);
        if (hp != 0) return i18n_.tr(loc, "dnd.ds.need_zero", {{"nick", nick}});

        // 只有真正掷出死亡豁免时才进入 roll；stat/手动调整等状态操作不润色。
        s_replyCat = "roll";
        int bonus = 0, advantage = 0;
        if (a.starts_with("优势") || a.starts_with("優勢")) advantage = 1;
        else if (a.starts_with("劣势") || a.starts_with("劣勢")) advantage = -1;
        if (advantage != 0) a = trim(a.substr(6));
        if (!a.empty() && (a[0] == '+' || a[0] == '-')) {
            auto r = rollFor(msg, "0" + a);   // "+1d4" → "0+1d4"
            if (r.ok()) bonus = r.modifiedTotal;
        }
        int d20 = engine_.roll("1d20").modifiedTotal;
        if (advantage != 0) {
            const int other = engine_.roll("1d20").modifiedTotal;
            if (advantage > 0 ? other > d20 : other < d20) d20 = other;
        }
        int total = d20 + bonus;
        int s = cards_.getAttr(user, group, "dssuccess").value_or(0);
        int f = cards_.getAttr(user, group, "dsfail").value_or(0);

        ReplyContent outcome;
        std::string status;
        if (d20 == 20) {
            // Medical miracle: regain 1 HP, reset counters.
            cards_.setAttr(user, group, "hp", 1);
            cards_.eraseAttr(user, group, "dssuccess"); cards_.eraseAttr(user, group, "dsfail");
            auto replyArgs = outcomeArgs(nick, "DS", "", std::to_string(d20), total, 10,
                i18n_.trFragment(loc, "dice.level.critical"));
            I18n::putFragment(replyArgs, "outcome", i18n_.trFragment(loc, "dnd.ds.miracle"));
            replyArgs.insert({{"total", std::to_string(total)}, {"s", "0"}, {"f", "0"}});
            return outcomeReply(loc, "death_save", "critical", "dnd.ds.result", replyArgs);
        }
        if (d20 == 1) { f += 2; outcome = i18n_.trFragment(loc, "dnd.ds.critfail"); }
        else if (total >= 10) { s += 1; outcome = i18n_.trFragment(loc, "dnd.ds.success"); }
        else { f += 1; outcome = i18n_.trFragment(loc, "dnd.ds.fail"); }
        if (s > 3) s = 3; if (f > 3) f = 3;
        cards_.setAttr(user, group, "dssuccess", s);
        cards_.setAttr(user, group, "dsfail", f);

        if (f >= 3) { status = "\n" + i18n_.tr(loc, "dnd.ds.dead", {{"nick", nick}});
            cards_.eraseAttr(user, group, "dssuccess"); cards_.eraseAttr(user, group, "dsfail"); }
        else if (s >= 3) { status = "\n" + i18n_.tr(loc, "dnd.ds.stabilized", {{"nick", nick}});
            cards_.eraseAttr(user, group, "dssuccess"); cards_.eraseAttr(user, group, "dsfail"); }

        const std::string grade = d20 == 1 ? "fumble" : total >= 10 ? "regular" : "failure";
        auto replyArgs = outcomeArgs(nick, "DS", "", std::to_string(d20), total, 10,
            i18n_.trFragment(loc, "dice.level." + grade));
        I18n::putFragment(replyArgs, "outcome", outcome);
        replyArgs.insert({{"total", std::to_string(total)}, {"s", std::to_string(s)}, {"f", std::to_string(f)}});
        // Terminal status remains visible regardless of which full reply was chosen.
        return outcomeReply(loc, "death_save", grade, "dnd.ds.result", replyArgs) + status;
    }

    // ─── DND5e mode toggle + d20 .rc + .buff (临时属性) ───────

    static bool dndSystem(const std::string& name) {
        const auto key = toLower(name);
        return key == "dnd" || key == "dnd5e" || key == "dnd5" || key == "5e" || key == "d&d";
    }
    bool dndModeOn(const Message& msg) const {
        // Old releases left dndMode=1 behind after .pc type/.set selected CoC.
        // Respect that explicit rule system before reading the legacy toggle.
        if (const auto pack = activeRulePack(msg)) {
            if (pack->mechanics == coc7r::profile || toLower(pack->name) == "coc7") return false;
        }
        const auto system = toLower(getGroupSetting(msg, "ruleSystem"));
        if (system == "coc7" || system == "coc7r") return false;
        const auto saved = getGroupSetting(msg, "dndMode");
        return saved.empty() ? dndSystem(system) : saved == "1";
    }
    void selectDndMode(const Message& msg, bool enabled) {
        setGroupSetting(msg, "dndMode", enabled ? "1" : "0");
        if (enabled) {
            setGroupSetting(msg, "ruleSystem", "dnd5e");
            setGroupSetting(msg, "groupDefaultDice", "20");
        } else if (dndSystem(getGroupSetting(msg, "ruleSystem"))) {
            setGroupSetting(msg, "ruleSystem", "coc7");
            setGroupSetting(msg, "groupDefaultDice", "100");
        }
    }
    void selectCocMode(const Message& msg) {
        const bool revised = coc7rOn(msg);
        setGroupSetting(msg, "dndMode", "0");
        setGroupSetting(msg, "ruleSystem", revised ? "coc7r" : "coc7");
        setGroupSetting(msg, "groupDefaultDice", "100");
    }

    static std::optional<std::string> dndAbilityName(const std::string& name) {
        // DND six abilities have stable storage names. Do not depend solely on the
        // global rule alias table: a loaded COC rule may map the same Chinese word
        // to a COC-specific card field.
        std::string key = toLower(name);
        static const std::array<std::pair<const char*, const char*>, 21> names{{
            {"力量", "力量"}, {"str", "力量"}, {"strength", "力量"},
            {"敏捷", "敏捷"}, {"dex", "敏捷"}, {"dexterity", "敏捷"},
            {"体质", "体质"}, {"con", "体质"}, {"constitution", "体质"},
            {"智力", "智力"}, {"int", "智力"}, {"intelligence", "智力"},
            {"感知", "感知"}, {"wis", "感知"}, {"wisdom", "感知"},
            {"魅力", "魅力"}, {"cha", "魅力"}, {"charisma", "魅力"},
            {"力量骰面初始值", "力量"}, {"敏捷骰面初始值", "敏捷"}, {"体质骰面初始值", "体质"}
        }};
        for (const auto& [alias, stable] : names) if (key == alias) return stable;
        return std::nullopt;
    }
    static bool isDndAbility(const std::string& name) {
        if (dndAbilityName(name)) return true;
        return dndAbilityName(CharacterCardStore::canonical(name)).has_value();
    }
    static bool isDndCardSpecial(const std::string& canonical) {
        if (isDndAbility(canonical)) return true;
        static const std::array<std::string, 13> special{{
            "生命值", "临时生命值", "铂金币", "金币", "银金币", "银币", "铜币",
            "hpmax", "先攻", "熟练加值", "护甲等级", "速度", "等级"}};
        return std::find(special.begin(), special.end(), canonical) != special.end();
    }
    static bool isDndCardSpecialInput(const std::string& input) {
        return isDndAbility(input) || isDndCardSpecial(CharacterCardStore::canonical(input));
    }
    static int dndAbilityModifier(int score) {
        int delta = score - 10;
        return delta >= 0 ? delta / 2 : -(((-delta) + 1) / 2);  // floor((score - 10) / 2)
    }
    /// 同一项 DND 技能的各种叫法，第一个是通用名称。
    static const std::vector<std::string>& dndSkillNames(const std::string& name) {
        static const std::vector<std::vector<std::string>> skills{
            {"运动", "運動", "athletics"}, {"体操", "體操", "特技", "杂技", "雜技", "acrobatics"}, {"巧手", "妙手", "sleight"},
            {"隐匿", "隱匿", "潜行", "潛行", "stealth"}, {"调查", "調查", "investigation"}, {"奥秘", "奧秘", "arcana"},
            {"历史", "歷史", "history"}, {"自然", "nature"}, {"宗教", "religion"},
            {"察觉", "察覺", "觉察", "覺察", "perception"}, {"洞悉", "洞察", "insight"}, {"驯兽", "馴獸", "驯养", "馴養"},
            {"医药", "醫藥", "医疗", "醫療", "medicine"}, {"求生", "生存", "survival"}, {"游说", "遊說", "说服", "說服", "persuasion"},
            {"欺瞒", "欺瞞", "欺骗", "欺騙", "欺诈", "欺詐", "deception"}, {"威吓", "威嚇", "恐吓", "恐嚇", "intimidation"}, {"表演", "performance"}};
        static const auto index = [] {
            std::map<std::string, const std::vector<std::string>*> out;
            for (const auto& names : skills) for (const auto& each : names) out[each] = &names;
            return out;
        }();
        static const std::vector<std::string> none;
        const auto found = index.find(toLower(name));
        return found == index.end() ? none : *found->second;
    }
    std::optional<int> dndSkillValue(const Message& msg, const std::string& attr) const {
        const auto recorded = [&](const std::string& name) -> std::optional<int> {
            const std::string saved = getUserSetting(msg, "dndskill:" + name);
            if (!saved.empty()) return parseIntOr(saved, 0);
            // Compatibility for cards recorded before DND skills were split out.
            return cards_.getAttr(msg.senderId, cardScope(msg), name);
        };
        if (const auto value = recorded(CharacterCardStore::canonical(attr))) return value;
        const auto star = (std::min)(attr.find('*'), attr.size());
        for (const auto& name : dndSkillNames(attr.substr(0, star)))
            if (const auto value = recorded(name + attr.substr(star))) return value;
        return std::nullopt;
    }
    /// 卡上没有直接录入时由属性推算：`力量调整值`、`力量豁免`、`运动`；
    /// 录入过 `运动*`、`力量豁免*` 的加上熟练加值。
    std::optional<int> dndDerivedValue(const Message& msg, const std::string& name) const {
        static const std::map<std::string, const char*> abilities{
            {"运动", "力量"}, {"体操", "敏捷"}, {"巧手", "敏捷"}, {"隐匿", "敏捷"}, {"调查", "智力"}, {"奥秘", "智力"},
            {"历史", "智力"}, {"自然", "智力"}, {"宗教", "智力"}, {"察觉", "感知"}, {"洞悉", "感知"}, {"驯兽", "感知"},
            {"医药", "感知"}, {"求生", "感知"}, {"游说", "魅力"}, {"欺瞒", "魅力"}, {"威吓", "魅力"}, {"表演", "魅力"}};
        const auto stored = dndSkillValue(msg, name);
        if (stored) return stored;
        std::string ability;
        bool proficient = true;
        const auto& names = dndSkillNames(name);
        if (const auto skill = abilities.find(names.empty() ? name : names.front()); skill != abilities.end()) ability = skill->second;
        else if (name.ends_with("豁免")) ability = name.substr(0, name.size() - std::string("豁免").size());
        else if (name.ends_with("调整值")) {
            ability = name.substr(0, name.size() - std::string("调整值").size());
            proficient = false;
        }
        if (ability.empty() || !isDndAbility(ability)) return std::nullopt;
        const auto score = effectiveAttr(msg, ability);
        if (!score) return std::nullopt;
        int value = dndAbilityModifier(*score);
        if (!proficient) return value;
        const int proficiency = dndSkillValue(msg, "熟练").value_or(2);
        if (const auto extra = dndSkillValue(msg, name + "*")) return value + *extra + proficiency;
        for (const auto& [key, extra] : listDndSkills(msg)) {   // 隐匿*0.5、隐匿*2
            const auto star = key.find('*');
            if (star == std::string::npos) continue;
            const auto skill = key.substr(0, star);
            if (skill != name && std::find(names.begin(), names.end(), toLower(skill)) == names.end()) continue;
            const double factor = std::strtod(key.c_str() + star + 1, nullptr);
            return value + extra + static_cast<int>(std::floor((std::clamp)(factor, 0.0, 100.0) * proficiency));
        }
        return value;
    }
    std::map<std::string, int> listDndSkills(const Message& msg) const {
        std::map<std::string, int> out;
        auto* st = db_.getStorage(); if (!st) return out;
        try { namespace orm = sqlite_orm;
            auto rows = st->get_all<UserSettingRow>(orm::where(
                orm::c(&UserSettingRow::userId) == msg.senderId and
                orm::c(&UserSettingRow::groupId) == cardScope(msg)));
            for (const auto& row : rows)
                if (row.key.rfind("dndskill:", 0) == 0 && !row.value.empty())
                    out[row.key.substr(9)] = parseIntOr(row.value, 0);
        } catch (...) {}
        // 随人物卡保存的熟练标记（迁入的卡用它在换卡时保留熟练项）。
        for (const auto& [name, value] : cards_.getAttrs(msg.senderId, cardScope(msg)))
            if (name.find('*') != std::string::npos) out.emplace(name, value);
        return out;
    }

    std::optional<std::string> tryHandleSetdnd(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("setdnd", 0) != 0) return std::nullopt;
        std::string a = toLower(trim(cmd.substr(6)));
        // 群模式切换需群管权限（与 .setcoc 同级，对齐原版 canRoomHost 门控）。
        if (a != "show" && !senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        if (a == "off" || a == "0" || a == "clr") { selectDndMode(msg, false); return i18n_.tr(loc, "setdnd.off"); }
        if (a == "on" || a == "1")               { selectDndMode(msg, true); return i18n_.tr(loc, "setdnd.on"); }
        if (a == "show") return i18n_.tr(loc, dndModeOn(msg) ? "setdnd.on" : "setdnd.off");
        if (a.empty()) { bool on = dndModeOn(msg); selectDndMode(msg, !on);  // .setdnd 切换
            return i18n_.tr(loc, on ? "setdnd.off" : "setdnd.on"); }
        return i18n_.tr(loc, "setdnd.usage");
    }

    // ── .buff: temporary attribute modifiers (user_settings key "buff:<attr>") ──
    int getBuff(const Message& msg, const std::string& attr) const {
        std::string v = getUserSetting(msg, "buff:" + CharacterCardStore::canonical(attr));
        return v.empty() ? 0 : parseIntOr(v, 0);
    }
    std::map<std::string, int> listBuffs(const Message& msg) const {
        std::map<std::string, int> out;
        auto* st = db_.getStorage(); if (!st) return out;
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<UserSettingRow>(orm::where(
                orm::c(&UserSettingRow::userId) == msg.senderId and
                orm::c(&UserSettingRow::groupId) == cardScope(msg)));
            for (auto& r : rows)
                if (r.key.rfind("buff:", 0) == 0) { int v = parseIntOr(r.value, 0); if (v) out[r.key.substr(5)] = v; }
        } catch (...) {}
        return out;
    }
    /// Card attribute + any active buff (the value DND checks/show should use).
    /// model.xml 衍生属性值（未显式设置时按公式算，如 闪避=敏捷/2、生命=&max_hp=(体质+体型)/10）。
    /// 公式里引用的属性：先取卡值，没有则递归取其衍生值（如 生命→max_hp→公式）。无则 nullopt。
    /// 规则包是否声明了这项属性的公式。
    static bool rulePackDerives(const std::string& canonical) {
        std::shared_lock<std::shared_mutex> lk(rulesLock());
        return rulePackDerivedRegistry().count(canonical) > 0;
    }
    std::optional<int> derivedAttr(const Message& msg, const std::string& attr, int depth = 0) const {
        if (coc7rRule(msg, "skills") || (coc7rRule(msg, "movement") && coc7r::canonical(attr) == "移动"))
            return coc7rAttr(msg, attr);
        return coreDerivedAttr(msg, attr, depth);
    }
    std::optional<int> coreDerivedAttr(const Message& msg, const std::string& attr, int depth = 0) const {
        if (depth > 8) return std::nullopt;   // 防环
        std::string formula;
        {
            std::shared_lock<std::shared_mutex> lk(rulesLock());
            const auto canon = CharacterCardStore::canonicalUnlocked(attr);
            // 规则包声明的派生关系优先（可覆盖内置/model.xml 同名公式）。
            auto& rp = rulePackDerivedRegistry();
            if (auto itp = rp.find(canon); itp != rp.end()) formula = itp->second;
            else {
                auto& reg = derivedRegistry();
                auto it = reg.find(canon);
                if (it == reg.end()) return std::nullopt;
                formula = it->second;
            }
        }
        auto look = [&](const std::string& n) -> std::optional<int> {
            if (auto v = cards_.getAttr(msg.senderId, cardScope(msg), n)) return v;
            return derivedAttr(msg, n, depth + 1);   // 卡上没有 → 递归衍生
        };
        return evalComputedFormula(formula, msg, look);
    }
    std::optional<int> effectiveAttr(const Message& msg, const std::string& attr) const {
        if (coc7rRule(msg, "skills")) {
            auto base=coc7rAttr(msg,attr); const int buff=getBuff(msg,profileAttribute(msg,attr));
            if (!base && buff==0) return {};
            return static_cast<int>((std::clamp)(int64_t(base.value_or(0))+buff,
                int64_t((std::numeric_limits<int>::min)()),int64_t((std::numeric_limits<int>::max)())));
        }
        auto base = cards_.getAttr(msg.senderId, cardScope(msg), attr);
        if (!base) base = evalStrAttr(msg, CharacterCardStore::canonical(attr));  // 关联属性求值
        if (!base) base = derivedAttr(msg, attr);   // 未设置 → model.xml 衍生值
        if (!base) base = defaultAttr(attr);        // 规则默认值（如 急救30）
        int buff = getBuff(msg, attr);
        if (!base && buff == 0) return std::nullopt;
        return base.value_or(0) + buff;
    }

    // 「公式属性」：值是投掷公式（如伤害加值 DB=1d4/-2），录入时存原文不摇、掷骰时展开。
    static bool isFormulaAttr(const std::string& canon) {
        return canon == "\xe4\xbc\xa4\xe5\xae\xb3\xe5\x8a\xa0\xe5\x80\xbc";   // 伤害加值
    }
    bool clearLegacyExpressionSettings(const Message& msg, const std::string& name) {
        auto* st = db_.getStorage(); if (!st) return false;
        bool removed = false;
        const auto key = CharacterCardStore::canonical(!name.empty() && name[0] == '&' ? name.substr(1) : name);
        const auto targetCard = cards_.boundCard(msg.senderId, cardScope(msg));
        namespace orm = sqlite_orm;
        for (const auto& row : st->get_all<UserSettingRow>(orm::where(
                orm::c(&UserSettingRow::userId) == msg.senderId))) {
            if (cards_.boundCard(msg.senderId, row.groupId) != targetCard) continue;
            for (const auto* prefix : {"sattr:", "attrf:", "wpn:", "attrfauto:"}) {
                const std::string p = prefix;
                if (row.key.rfind(p, 0) == 0 && CharacterCardStore::canonical(row.key.substr(p.size())) == key) {
                    st->remove<UserSettingRow>(row.id); removed = true; break;
                }
            }
        }
        return removed;
    }
    void setCardExpression(const Message& msg, const std::string& name, const std::string& expression) {
        clearLegacyExpressionSettings(msg, name);
        cards_.setValueByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)),
            "&" + CharacterCardStore::canonical(name), expression);
        setFormulaAuto(msg, name, false);
    }
    bool formulaAuto(const Message& msg, const std::string& name) const {
        const auto flags = cards_.getValueByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)), "__NativeFormulaAuto");
        const auto key = CharacterCardStore::canonical(name);
        if (flags && flags->is_object() && flags->contains(key) && (*flags)[key].is_boolean()) return (*flags)[key].get<bool>();
        return getUserSetting(msg, "attrfauto:" + key) == "1";
    }
    void setFormulaAuto(const Message& msg, const std::string& name, bool automatic) {
        const auto card = cards_.boundCard(msg.senderId, cardScope(msg));
        auto flags = cards_.getValueByName(msg.senderId, card, "__NativeFormulaAuto").value_or(json::object());
        if (!flags.is_object()) flags = json::object();
        flags[CharacterCardStore::canonical(name)] = automatic;
        cards_.setValueByName(msg.senderId, card, "__NativeFormulaAuto", flags);
    }
    std::string getFormulaAttr(const Message& msg, const std::string& canon) const {
        auto expressions = cards_.getExpressionsByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)));
        const auto it = expressions.find(CharacterCardStore::canonical(canon));
        return it == expressions.end() ? getUserSetting(msg, "attrf:" + canon) : it->second;
    }
    void setFormulaAttr(const Message& msg, const std::string& canon, const std::string& f) {
        setCardExpression(msg, canon, f);
    }

    // COC7 伤害加值(DB) —— 按 力量+体型 之和查表，返回投掷公式原文（-2/-1/0/1d4/1d6/2d6…）。
    // 表：<65 -2，<85 -1，<125 0，<165 1d4，<205 1d6，之后每满 80 点多 1d6。
    static std::string coc7DamageBonus(int strPlusSiz) {
        if (strPlusSiz < 65)  return "-2";
        if (strPlusSiz < 85)  return "-1";
        if (strPlusSiz < 125) return "0";
        if (strPlusSiz < 165) return "1d4";
        if (strPlusSiz < 205) return "1d6";
        int n = 2 + (strPlusSiz - 205) / 80;
        return std::to_string(n) + "d6";
    }
    // 本卡当前生效的 DB 公式：手动/已存的 attrf 优先；未存则按 力量+体型 现算（供 +db 展开）。空=无法确定。
    std::string effectiveDamageBonus(const Message& msg) const {
        std::string f = getFormulaAttr(msg, "\xe4\xbc\xa4\xe5\xae\xb3\xe5\x8a\xa0\xe5\x80\xbc");  // 伤害加值
        if (!f.empty()) return f;
        auto sv = cards_.getAttr(msg.senderId, cardScope(msg), "\xe5\x8a\x9b\xe9\x87\x8f");  // 力量
        auto zv = cards_.getAttr(msg.senderId, cardScope(msg), "\xe4\xbd\x93\xe5\x9e\x8b");  // 体型
        if (sv && zv) return coc7DamageBonus(*sv + *zv);
        return "";
    }

    // 「关联/表达式属性」：值是引用其它属性的算式（如 物防=敏捷+1 / pd='dex+1'），
    // 存原文字符串，读取时按当前属性值求值（联动）。存在 user_settings "sattr:<canon>"。
    std::string getStrAttr(const Message& msg, const std::string& canon) const {
        auto expressions = cards_.getExpressionsByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)));
        const auto it = expressions.find(CharacterCardStore::canonical(canon));
        return it == expressions.end() ? getUserSetting(msg, "sattr:" + canon) : it->second;
    }
    void setStrAttr(const Message& msg, const std::string& canon, const std::string& expr) {
        setCardExpression(msg, canon, expr);
    }
    // 列出本人本群所有表达式属性（canon → 表达式），供 .st show / .st 列举。
    std::map<std::string, std::string> listStrAttrs(const Message& msg) const {
        std::map<std::string, std::string> out = cards_.getExpressionsByName(msg.senderId,
            cards_.boundCard(msg.senderId, cardScope(msg)));
        auto* st = db_.getStorage(); if (!st) return out;
        try { namespace orm = sqlite_orm;
            auto rows = st->get_all<UserSettingRow>(
                orm::where(orm::c(&UserSettingRow::userId) == msg.senderId
                    and orm::c(&UserSettingRow::groupId) == cardScope(msg)));
            for (auto& r : rows)
                if (!r.value.empty()) for (const auto* prefix : {"sattr:", "attrf:", "wpn:"}) {
                    const std::string p = prefix;
                    if (r.key.rfind(p, 0) == 0) out.try_emplace(CharacterCardStore::canonical(r.key.substr(p.size())), r.value);
                }
        } catch (...) {}
        return out;
    }
    // 求一个表达式属性的当前值（按引用的其它属性求值）。失败→nullopt。
    std::optional<int> evalStrAttr(const Message& msg, const std::string& canon) const {
        std::string e = getStrAttr(msg, canon);
        if (e.empty()) return std::nullopt;
        if (!e.empty() && e[0] == '-') { /* 负号开头由 eval 处理 */ }
        return evalComputedFormula(e, msg);
    }
    /// 把掷骰表达式里的「公式属性」引用（db/DB/伤害加值…）替换成其存储的公式（带括号）。
    /// 如 .r 1d4+db（db 存了 1d4）→ 1d4+(1d4)。未录入则原样。
    std::string substituteFormulaAttrs(const std::string& expr, const Message& msg) const {
        // 未单独录入 DB 时也按 力量+体型 现算，避免 +db 被当骰子(d100 奖励骰)。
        std::string f = effectiveDamageBonus(msg);  // 伤害加值（手动优先，未存则现算）
        if (f.empty() || expr.empty()) return expr;
        std::string repl = "(" + f + ")", out = expr;
        static const char* toks[] = { "\xe4\xbc\xa4\xe5\xae\xb3\xe5\x8a\xa0\xe5\x80\xbc",  // 伤害加值
            "DamageBonus", "db", "DB", "Db", "dB" };
        for (auto* t : toks) {
            std::string tok = t; size_t p = 0;
            while ((p = out.find(tok, p)) != std::string::npos) {
                bool okB = (p == 0) || !std::isalnum((unsigned char)out[p - 1]);
                size_t e = p + tok.size();
                bool okA = (e >= out.size()) || !std::isalnum((unsigned char)out[e]);
                if (okB && okA) { out.replace(p, tok.size(), repl); p += repl.size(); }
                else p = e;
            }
        }
        return out;
    }

    bool autoCardEnabled() const { return cfg_.get<bool>("dice/auto_card", true); }
    /// 某次 .st 改动是否影响生命/理智/魔法（决定是否追加卡面摘要，避免改技能也刷摘要）。
    /// 两边都 canonical 化比对，规避「生命↔体力」这类同义词不一致。
    static bool touchesVital(const std::map<std::string, int>& changes) {
        static const char* seeds[] = {
            "\xe4\xbd\x93\xe8\xb4\xa8", "\xe4\xbd\x93\xe5\x9e\x8b", "\xe6\x84\x8f\xe5\xbf\x97",   // 体质 体型 意志
            "\xe5\x85\x8b\xe8\x8b\x8f\xe9\xb2\x81\xe7\xa5\x9e\xe8\xaf\x9d",                       // 克苏鲁神话
            "\xe7\x94\x9f\xe5\x91\xbd", "\xe7\x90\x86\xe6\x99\xba", "\xe9\xad\x94\xe6\xb3\x95" };  // 生命 理智 魔法
        std::set<std::string> vc;
        for (auto* s : seeds) vc.insert(CharacterCardStore::canonical(s));
        // 字面别名兜底（规避个别 canonical 异常）。
        static const std::set<std::string> raw = {
            "\xe4\xbd\x93\xe8\xb4\xa8","\xe4\xbd\x93\xe5\x9e\x8b","\xe6\x84\x8f\xe5\xbf\x97",      // 体质 体型 意志
            "\xe7\x94\x9f\xe5\x91\xbd","\xe4\xbd\x93\xe5\x8a\x9b","\xe7\x90\x86\xe6\x99\xba","\xe9\xad\x94\xe6\xb3\x95",  // 生命 体力 理智 魔法
            "\xe5\x85\x8b\xe8\x8b\x8f\xe9\xb2\x81\xe7\xa5\x9e\xe8\xaf\x9d",                          // 克苏鲁神话
            "CON","SIZ","POW","HP","SAN","MP","STR","DEX",
            "\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc","\xe7\x90\x86\xe6\x99\xba\xe5\x80\xbc","\xe9\xad\x94\xe6\xb3\x95\xe5\x80\xbc" };  // 生命值 理智值 魔法值
        for (auto& [k, _] : changes)
            if (vc.count(CharacterCardStore::canonical(k)) || raw.count(k) || raw.count(CharacterCardStore::canonical(k)))
                return true;
        return false;
    }

    std::string handleBuff(Locale loc, const std::string& args, const Message& msg) {
        const std::string nick = displayName(msg);
        std::string a = trim(args), la = toLower(a);
        if (a.empty() || la == "show") {
            auto bs = listBuffs(msg);
            return bs.empty() ? i18n_.tr(loc, "buff.empty", {{"nick", nick}})
                              : i18n_.tr(loc, "buff.show", {{"nick", nick}, {"detail", joinAttrs(bs)}});
        }
        if (la == "clr" || la == "clear") {
            auto* st = db_.getStorage();
            if (st) try { namespace orm = sqlite_orm;
                auto rows = st->get_all<UserSettingRow>(orm::where(
                    orm::c(&UserSettingRow::userId) == msg.senderId and
                    orm::c(&UserSettingRow::groupId) == cardScope(msg)));
                for (auto& r : rows) if (r.key.rfind("buff:", 0) == 0)
                    st->remove_all<UserSettingRow>(orm::where(orm::c(&UserSettingRow::id) == r.id));
            } catch (...) {}
            return i18n_.tr(loc, "buff.cleared", {{"nick", nick}});
        }
        if (la.rfind("del", 0) == 0) {
            std::istringstream iss(trim(a.substr(3))); std::string t;
            while (iss >> t) clearUserSetting(msg, "buff:" + CharacterCardStore::canonical(t));
            return i18n_.tr(loc, "buff.deleted", {{"nick", nick}});
        }
        // Entries: "属性:值" / "属性=值" / "属性±表达式"（值/表达式可含骰点，立即求值为整数）。
        std::map<std::string, int> changes;
        std::istringstream iss(a); std::string tok;
        while (iss >> tok) {
            size_t sp = tok.find_first_of(":=+-");
            if (sp == std::string::npos || sp == 0) continue;
            std::string name = tok.substr(0, sp);
            bool adjust = (tok[sp] == '+' || tok[sp] == '-');
            std::string valStr = adjust ? tok.substr(sp) : tok.substr(sp + 1);
            if (valStr.empty()) continue;
            int val;
            if (adjust) { auto r = rollFor(msg, "0" + valStr); if (!r.ok()) continue; val = getBuff(msg, name) + r.modifiedTotal; }
            else { auto r = rollFor(msg, valStr); val = r.ok() ? r.modifiedTotal : parseIntOr(valStr, 0); }
            std::string key = "buff:" + CharacterCardStore::canonical(name);
            if (val == 0) clearUserSetting(msg, key); else setUserSetting(msg, key, std::to_string(val));
            changes[CharacterCardStore::canonical(name)] = val;
        }
        if (changes.empty()) return i18n_.tr(loc, "buff.usage");
        return i18n_.tr(loc, "buff.set", {{"nick", nick}, {"detail", joinAttrs(changes)}});
    }

    /// DND5e d20 check (.rc when DND mode is on): d20 + 属性调整(含 buff) [优势/劣势].
    std::string handleDndCheck(Locale loc, const Message& msg, const std::string& rest) {
        std::string s = trim(rest);
        if (const auto mark = s.find('#'); mark != std::string::npos && isAllDigits(s.substr(0, mark))) {   // 3#力量
            const int turns = (std::clamp)(parseIntOr(s.substr(0, mark), 1), 1, 10);
            std::string out;
            for (int i = 0; i < turns; ++i) out += (i ? "\n" : "") + handleDndCheck(loc, msg, s.substr(mark + 1));
            return out;
        }
        // 优势、劣势写在前面或后面都可以；`dc15` 给出目标值。
        int adv = 0, dc = -1;
        for (const auto& [word, side] : {std::pair{"优势", 1}, {"優勢", 1}, {"劣势", -1}, {"劣勢", -1}})
            if (s.starts_with(word)) { adv = side; s = trim(s.substr(6)); break; }
        {
            std::istringstream words(s);
            std::string kept;
            for (std::string word; words >> word;) {
                const auto lower = toLower(word);
                if (lower.size() > 2 && lower.starts_with("dc") && isAllDigits(lower.substr(2))) dc = parseIntOr(lower.substr(2), -1);
                else if (!kept.empty() && (word == "优势" || word == "優勢")) adv = 1;
                else if (!kept.empty() && (word == "劣势" || word == "劣勢")) adv = -1;
                else kept += (kept.empty() ? "" : " ") + word;
            }
            s = kept;
        }
        if (s.empty()) return i18n_.tr(loc, "dnd.rc.usage");

        auto [first, remainder] = splitCommand(s);
        // "力量+2-1"、"力量 +2 -1 开门"、"运动+1d4"、"力量*2": the whole chain applies to the
        // modifier through the shared arithmetic module (previously only "+2" was read).
        std::string namePart = first, adjExpr;
        if (size_t pm = first.find_first_of("+-*/%^"); pm != std::string::npos && pm > 0) {
            namePart = first.substr(0, pm);
            adjExpr = first.substr(pm);
        }
        while (!remainder.empty()) {
            auto [token, after] = splitCommand(remainder);
            if (!arith::isModifierTail(token)) break;
            adjExpr += token;
            remainder = trim(after);
        }
        const auto modifierOf = [&](const std::string& name) -> std::optional<int> {
            if (isDndAbility(name)) {
                const auto score = effectiveAttr(msg, name);
                return score ? std::optional(dndAbilityModifier(*score)) : std::nullopt;
            }
            // 不取 COC 的技能初始值：`.rc 潜行` 是敏捷调整值，不是 +20。
            const auto key = CharacterCardStore::canonical(name);
            auto value = dndDerivedValue(msg, name);
            if (!value) value = evalStrAttr(msg, key);
            if (!value && rulePackDerives(key)) value = derivedAttr(msg, name);
            const int buff = getBuff(msg, key);
            return value || buff ? std::optional(value.value_or(0) + buff) : std::nullopt;
        };
        int mod = 0;
        const bool startsWithDice = std::isdigit(static_cast<unsigned char>(namePart[0])) || namePart[0] == '(';
        if (isAllDigits(namePart)) { mod = parseIntOr(namePart, 0); }
        else if (startsWithDice && !adjExpr.empty()) {}   // 1d4+力量：整段一起算
        else if (const auto v = modifierOf(namePart)) mod = *v;
        else return i18n_.tr(loc, "dice.check.no_card", {{"attr", namePart}});
        std::string adjNote;
        if (!adjExpr.empty()) {
            auto outcome = arith::evaluate((startsWithDice ? namePart : "(" + std::to_string(mod) + ")") + adjExpr, modifierOf, arithRoller());
            if (!outcome.value)
                return i18n_.tr(loc, "dice.check.bad_expression", {{"expr", namePart + adjExpr}});
            mod = *outcome.value;
            adjNote = checkDiceNote(outcome);
        }
        first = namePart + adjExpr + adjNote;

        int d1 = engine_.roll("1d20").modifiedTotal;
        int rolled = d1; std::string rollStr = "1d20=" + std::to_string(d1);
        if (adv != 0) {
            int d2 = engine_.roll("1d20").modifiedTotal;
            // Ternary (not std::max/min) — avoids the Windows min/max macro clash.
            rolled = adv > 0 ? (d1 > d2 ? d1 : d2) : (d1 < d2 ? d1 : d2);
            rollStr = std::string(adv > 0 ? "\xe4\xbc\x98\xe5\x8a\xbf" : "\xe5\x8a\xa3\xe5\x8a\xbf")  // 优势/劣势
                + "[" + std::to_string(d1) + "," + std::to_string(d2) + "]\xe2\x86\x92" + std::to_string(rolled);
        }
        int total = rolled + mod;
        std::string modStr = (mod >= 0 ? "+" : "") + std::to_string(mod);
        std::string label = remainder.empty() ? first : remainder;
        addCommandInfoItem("rc", "dnd5e", displayNameRaw(msg),
            {{"expr", "D20" + modStr}, {"reason", first}, {"result", total}});
        return i18n_.tr(loc, "dnd.rc.result",
            {{"nick", displayName(msg)}, {"attr", label}, {"roll", rollStr},
             {"mod", modStr}, {"total", std::to_string(total)}, {"command", trim(msg.content)}})
            + (dc < 0 ? "" : "\n" + i18n_.tr(loc, total >= dc ? "dnd.rc.pass" : "dnd.rc.miss", {{"dc", std::to_string(dc)}}));
    }

    // DND ability-modifier check. Ability scores are converted with
    // floor((score - 10) / 2); non-ability names use the separate dndskill: store.
    std::optional<std::string> tryHandleRdc(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("rdc", 0) != 0) return std::nullopt;
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        if (!dndModeOn(msg)) return i18n_.tr(loc, "dnd.rdc.mode_off");
        std::string s = trim(cmd.substr(3));
        if (s.empty()) return i18n_.tr(loc, "dnd.rdc.usage");

        std::vector<std::string> tokens;
        { std::istringstream iss(s); std::string token; while (iss >> token) tokens.push_back(token); }
        int turns = 1, advantage = 0, staticExtra = 0, threshold = -1;
        std::string diceExtra;
        if (!tokens.empty()) {
            size_t hash = tokens.front().find('#');
            if (hash != std::string::npos) {
                std::string count = tokens.front().substr(0, hash);
                if (!count.empty() && isAllDigits(count)) turns = parseIntOr(count, 1);
                std::string tail = tokens.front().substr(hash + 1);
                if (tail.empty()) tokens.erase(tokens.begin()); else tokens.front() = tail;
            }
        }
        if (turns < 1 || turns > 9) return i18n_.tr(loc, "dnd.rdc.turns");
        if (!tokens.empty()) {
            std::string flag = toLower(tokens.front());
            if (flag == "b") { advantage = 1; tokens.erase(tokens.begin()); }
            else if (flag == "p") { advantage = -1; tokens.erase(tokens.begin()); }
        }
        if (!tokens.empty() && isAllDigits(tokens.back())) {
            threshold = parseIntOr(tokens.back(), -1);
            tokens.pop_back();
        }
        // .rdc accepts both the documented spaced form (`力量 +2`) and the
        // original Dice! compact form (`+1d4力量`).  A dice expression is rolled
        // afresh for every round; a plain signed integer remains a static bonus.
        auto appendExtra = [&](const std::string& raw) {
            if (raw.empty()) return;
            if (raw.find_first_of("dD") != std::string::npos) diceExtra += raw;
            // "+2-1"、"+2*3": evaluate the whole chain, not just the first number.
            else staticExtra += arith::evaluate("0" + raw, {}).value.value_or(parseIntOr(raw, 0));
        };
        auto takeLeadingExtra = [&](std::string& token) {
            if (token.empty() || (token[0] != '+' && token[0] != '-')) return false;
            size_t end = 1;
            while (end < token.size()) {
                const unsigned char ch = static_cast<unsigned char>(token[end]);
                if (!(std::isdigit(ch) || ch == 'd' || ch == 'D' || ch == '+' || ch == '-' ||
                      ch == '*' || ch == '/' || ch == '(' || ch == ')')) break;
                ++end;
            }
            if (end == 1) return false;
            appendExtra(token.substr(0, end));
            token.erase(0, end);
            return true;
        };

        // A compact leading modifier may be immediately followed by a Chinese
        // (or ASCII) ability/skill name: `+1d4力量` / `+1d4strength`.
        if (!tokens.empty() && !tokens.front().empty() &&
            (tokens.front()[0] == '+' || tokens.front()[0] == '-')) {
            std::string first = tokens.front();
            if (takeLeadingExtra(first)) {
                if (first.empty()) tokens.erase(tokens.begin());
                else tokens.front() = first;
            }
        }

        std::string attr;
        if (!tokens.empty() && !tokens.front().empty() && tokens.front()[0] != '+' && tokens.front()[0] != '-') {
            attr = tokens.front();
            tokens.erase(tokens.begin());
            size_t plusMinus = attr.find_first_of("+-");
            if (plusMinus != std::string::npos && plusMinus > 0) {
                appendExtra(attr.substr(plusMinus));
                attr = attr.substr(0, plusMinus);
            }
        }
        if (!tokens.empty() && !tokens.front().empty() && (tokens.front()[0] == '+' || tokens.front()[0] == '-')) {
            std::string extraToken = tokens.front();
            if (takeLeadingExtra(extraToken)) {
                tokens.erase(tokens.begin());
                if (!extraToken.empty()) tokens.insert(tokens.begin(), extraToken);
            }
        }
        std::string reason;
        for (const auto& token : tokens) { if (!reason.empty()) reason += " "; reason += token; }

        int abilityModifier = 0;
        std::string label = attr.empty() ? "D20" : attr;
        if (!attr.empty()) {
            std::string canonical = CharacterCardStore::canonical(attr);
            // A separately stored DND skill always wins. Otherwise an existing
            // numeric card attribute is an ability score (including legacy cards
            // created before the split), so turn it into the DND adjustment value.
            // This deliberately follows the live card lookup rather than a fixed
            // alias list: rule packs are allowed to customize attribute canonicals.
            const std::string skillKey = "dndskill:" + canonical;
            const bool isAbility = isDndAbility(attr);
            // Keep the original token here, matching `.rc` exactly; effectiveAttr
            // performs its own canonicalization during the card lookup.
            auto score = effectiveAttr(msg, attr);
            if (isAbility && score) {
                // Go through the normal card lookup chain so ability aliases and any
                // active derived value stay consistent with `.rc` / `.st show`.
                // effectiveAttr already includes a temporary buff in the score, so do
                // not add getBuff again here.
                abilityModifier = dndAbilityModifier(*score);
            } else {
                auto skill = dndDerivedValue(msg, attr);
                if (!skill) return i18n_.tr(loc, "dnd.rdc.no_value", {{"attr", attr}});
                abilityModifier = *skill + getBuff(msg, canonical);
            }
        }

        std::string detail;
        std::vector<I18n::Args> roundArgs;
        std::vector<std::optional<std::string>> roundReplies;
        bool hasOutcomeReply = false;
        for (int round = 1; round <= turns; ++round) {
            int first = engine_.roll("1d20").modifiedTotal, chosen = first;
            int second = 0;
            if (advantage != 0) {
                second = engine_.roll("1d20").modifiedTotal;
                chosen = advantage > 0 ? (first > second ? first : second) : (first < second ? first : second);
            }
            int rolledExtra = 0;
            if (!diceExtra.empty()) {
                auto extraRoll = rollFor(msg, "0" + diceExtra);  // "+1d4" → "0+1d4"
                if (!extraRoll.ok()) return rollError(loc, extraRoll.error);
                rolledExtra = extraRoll.modifiedTotal;
            }
            int total = chosen + rolledExtra + staticExtra + abilityModifier;
            std::string formula = advantage == 0 ? "D20" :
                std::string(advantage > 0 ? "B(" : "P(") + std::to_string(first) + "," + std::to_string(second) + ")";
            std::string values = std::to_string(chosen);
            if (!diceExtra.empty()) {
                std::string diceFormula = diceExtra;
                for (char& ch : diceFormula) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
                formula += diceFormula;
                values += (rolledExtra >= 0 ? "+" : "") + std::to_string(rolledExtra);
            }
            if (staticExtra != 0) {
                formula += (staticExtra >= 0 ? "+" : "") + std::to_string(staticExtra);
                values += (staticExtra >= 0 ? "+" : "") + std::to_string(staticExtra);
            }
            if (abilityModifier != 0) {
                formula += (abilityModifier >= 0 ? "+" : "") + std::to_string(abilityModifier);
                values += (abilityModifier >= 0 ? "+" : "") + std::to_string(abilityModifier);
            }
            std::string roundDetail = formula + "=" + values + "=" + std::to_string(total);
            if (threshold >= 0) {
                roundDetail += total > threshold ? ">" : total < threshold ? "<" : "=";
                roundDetail += std::to_string(threshold) + (total >= threshold ? " 成功" : " 失败");
                const std::string grade = total >= threshold ? "regular" : "failure";
                auto args = outcomeArgs(displayName(msg), label, reason, formula + "=" + values + "=" + std::to_string(total),
                    total, threshold, i18n_.trFragment(loc, "dice.level." + grade));
                args.insert({{"detail", roundDetail}, {"total", std::to_string(total)},
                    {"mod", std::to_string(rolledExtra + staticExtra + abilityModifier)},
                    {"threshold", std::to_string(threshold)}, {"turn", std::to_string(round)}});
                auto reply = i18n_.trCandidates(loc, check_reply::candidates("dnd_check", grade), args);
                hasOutcomeReply = hasOutcomeReply || reply.has_value();
                args["reason"] = reason.empty() ? "" : "（" + reason + "）";
                roundArgs.push_back(std::move(args));
                roundReplies.push_back(std::move(reply));
            }
            if (!detail.empty()) detail += "\n";
            detail += roundDetail;
        }
        if (hasOutcomeReply) {
            std::string out;
            for (size_t i = 0; i < roundReplies.size(); ++i) {
                if (i) out += "\n";
                out += roundReplies[i] ? *roundReplies[i] : i18n_.tr(loc, "dnd.rdc.result", roundArgs[i]);
            }
            return out;
        }
        return i18n_.tr(loc, "dnd.rdc.result", {{"nick", displayName(msg)}, {"attr", label},
            {"reason", reason.empty() ? "" : "（" + reason + "）"}, {"detail", detail},
            {"threshold", threshold >= 0 ? std::to_string(threshold) : ""}});
    }

    qq_rich::Card characterStatus(Locale loc, const Message& msg) const {
        qq_rich::Card card;
        const auto bound = cards_.boundCard(msg.senderId, cardScope(msg));
        card.title = i18n_.tr(loc, "qq_rich.title", {{"name", displayNameRaw(msg, bound)}});
        card.footer = i18n_.tr(loc, bound.empty() ? "qq_rich.unbound" : "qq_rich.bound");
        card.changeLabel = i18n_.tr(loc, "qq_rich.changes");
        for (const auto& [label, attr] : std::vector<std::pair<std::string, std::string>>{
                 {"HP", "生命"}, {"SAN", "理智"}, {"MP", "魔法"}}) {
            // Missing data stays missing; maxima follow the existing card rules.
            const auto canon = CharacterCardStore::canonical(attr);
            if (auto current = cards_.getAttr(msg.senderId, cardScope(msg), canon)) {
                auto maximum = attrMax(canon, msg);
                if (!maximum) maximum = derivedAttr(msg, label == "HP" ? "最大生命值"
                    : label == "SAN" ? "最大理智值" : "最大魔法值");
                card.vitals.push_back({label, *current, maximum});
            }
        }
        const auto prefixes = commandPrefixes();
        const auto prefix = prefixes.empty() ? "." : prefixes.front();
        card.commands = {
            {i18n_.tr(loc, "qq_rich.status"), prefix + "pc status"},
            {i18n_.tr(loc, "qq_rich.show"), prefix + "pc show"},
            {i18n_.tr(loc, "qq_rich.edit"), prefix + "st "},
            {i18n_.tr(loc, "qq_rich.check"), prefix + (dndModeOn(msg) ? "rc " : "ra ")}
        };
        return card;
    }
    std::string withOfficialCard(Locale loc, const Message& msg, std::string reply,
                                const std::map<std::string, int>& before = {},
                                const std::map<std::string, int>& changes = {},
                                std::optional<std::string> compactBody = std::nullopt) {
        if (msg.platform != "qq_official" || msg.type == MessageType::kChannel
            || cards_.cardLocked(msg.senderId, cardScope(msg), "r")) return reply;
        auto card = characterStatus(loc, msg);
        card.original = reply;
        for (const auto& [label, requestedAfter] : changes) {
            const auto after = cards_.getAttr(msg.senderId, cardScope(msg), label).value_or(requestedAfter);
            const auto it = before.find(label);
            if (it != before.end() && it->second == after) continue;
            card.changes.push_back({label, it == before.end() ? std::nullopt : std::optional<int>(it->second), after});
        }
        if (!card.changes.empty()) card.body = std::move(compactBody);
        officialCard_ = std::make_shared<const qq_rich::Card>(std::move(card));
        return reply;
    }

    // ─── .st — character card set/show/clear/del ─────────────

    // 清空该用户在本卡作用域下所有「卡相关」user_settings（关联属性 sattr: /
    // 公式属性 attrf: / 武器 wpn: / 上限 max:）。.st clr 原先只清 CharacterCard 整数属性，
    // 这些存在 user_settings 里的会残留（.st show 仍显示、.st clr 清不掉、回执报 card empty）。
    bool clearCardUserSettings(const Message& msg) {
        auto* st = db_.getStorage(); if (!st) return false;
        bool removed = false;
        const auto targetCard = cards_.boundCard(msg.senderId, cardScope(msg));
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<UserSettingRow>(orm::where(
                orm::c(&UserSettingRow::userId) == msg.senderId));
            for (auto& r : rows) {
                if (cards_.boundCard(msg.senderId, r.groupId) != targetCard) continue;
                if (r.key.rfind("sattr:", 0) == 0 || r.key.rfind("attrf:", 0) == 0
                    || r.key.rfind("attrfauto:", 0) == 0   // DB 自动/手动标记
                    || r.key.rfind("wpn:", 0) == 0 || r.key.rfind("max:", 0) == 0
                    || r.key.rfind("dndskill:", 0) == 0) { // DND 独立技能检定加值
                    st->remove<UserSettingRow>(r.id); removed = true;
                }
            }
        } catch (...) {}
        return removed;
    }

    /// 「希亚-力量50 敏捷60」：改写成 `希亚::力量50 敏捷60`。左边是已知属性时仍是增减（hp-力量）。
    static std::string namedCardForm(const std::string& text) {
        const size_t dash = text.find('-');
        if (dash == std::string::npos || dash == 0) return text;
        const std::string name = trim(text.substr(0, dash));
        const std::string content = trim(text.substr(text.find_first_not_of('-', dash) == std::string::npos ? text.size() : text.find_first_not_of('-', dash)));
        if (name.empty() || name.find_first_of("0123456789 +-*/=:&|'\"(") != std::string::npos || knownCardField(name)) return text;
        const size_t end = content.find_first_of("0123456789 +-*/=:&|'\"(");
        return end != std::string::npos && end > 0 && knownCardField(content.substr(0, end)) ? name + "::" + content : text;
    }
    static bool knownCardField(const std::string& name) {
        const auto key = CharacterCardStore::canonical(name);
        return card_sheet::classify(key) != card_sheet::Kind::kSkill || defaultAttr(key).has_value() || isDndAbility(name);
    }

    /// DND：生命值被扣到 0 时昏迷；溢出的伤害达到生命上限时直接死亡；昏迷中受伤记一次死亡豁免失败。
    std::string dndDamageNote(Locale loc, const Message& msg, int hp, int damage, std::optional<int> maximum) {
        if (damage <= 0 || damage < hp) return {};
        const std::string user = msg.senderId, group = cardScope(msg);
        const bool overwhelmed = maximum && *maximum > 0 && damage - hp >= *maximum;
        if (!overwhelmed && hp > 0) return i18n_.tr(loc, "dnd.hp.down", {{"nick", displayName(msg)}});
        const int failures = cards_.getAttr(user, group, "dsfail").value_or(0) + 1;
        if (overwhelmed || failures >= 3) {
            for (const char* counter : {"dssuccess", "dsfail"}) cards_.eraseAttr(user, group, counter);
            return i18n_.tr(loc, overwhelmed ? "dnd.hp.dead" : "dnd.ds.dead", {{"nick", displayName(msg)}});
        }
        cards_.setAttr(user, group, "dsfail", failures);
        return i18n_.tr(loc, "dnd.hp.hurt", {{"nick", displayName(msg)},
            {"s", std::to_string(cards_.getAttr(user, group, "dssuccess").value_or(0))}, {"f", std::to_string(failures)}});
    }

    std::optional<std::string> tryHandleST(Locale loc, const Message& msg,
                                           const std::string& cmd) {
        if (toLower(cmd).rfind("st", 0) != 0) return std::nullopt;
        std::string rest = trim(cmd.substr(2));
        const std::string nick = displayName(msg);
        const std::string user = msg.senderId;
        const std::string group = cardScope(msg);
        rest = command_spacing::subcommand(toLower(rest).starts_with("json ") ? rest : card_text::halfWidth(rest), {"del", "show", "rm"});
        std::string lrest = toLower(rest);

        if (rest.empty()) return i18n_.tr(loc, "card.st.usage");
        if (lrest == "rm" || lrest.starts_with("rm ")) { rest = "del" + rest.substr(2); lrest = toLower(rest); }
        rest = namedCardForm(rest);

        // `.st 卡名::力量50 …`：录入到自己的另一张卡，没有时新建。
        if (const size_t mark = rest.find("::"); mark != std::string::npos && lrest.rfind("json ", 0) != 0
            && rest.substr(0, mark).find_first_of("=&") == std::string::npos) {
            Message target = msg;
            std::string content = trim(rest.substr(mark + 2));
            if (const std::string name = trim(rest.substr(0, mark)); !name.empty()) {
                if (content.empty()) return i18n_.tr(loc, "card.st.usage");
                if (!cards_.cardExists(user, name) && !cards_.createCard(user, name))
                    return i18n_.tr(loc, "pc.new_usage");
                if (!target.extra.is_object()) target.extra = json::object();
                target.extra["__card"] = name;
            }
            return tryHandleST(loc, target, "st " + content);
        }

        // 原版卡片锁定（CharaCard::locked）：w=锁写（set/del/clr 拒），r=锁读（show 拒）。
        const bool lockedW = cards_.cardLocked(user, group, "w");

        if (lrest == "clr") {
            if (lockedW) return i18n_.tr(loc, "card.locked_w");
            bool had = cards_.clear(user, group);
            had = clearCardUserSettings(msg) || had;   // 连带清关联属性/公式/武器/上限
            return i18n_.tr(loc, had ? "card.cleared" : "card.empty", {{"nick", nick}});
        }
        if (lrest == "show" || lrest.rfind("show ", 0) == 0) {
            Message other = msg;   // `.st show 卡名:力量`
            if (std::string content = trim(rest.substr(4)); selectNamedCard(other, content))
                return tryHandleST(loc, other, "st show " + content);
            if (cards_.cardLocked(user, group, "r")) return i18n_.tr(loc, "card.locked_r");
            std::string attr = trim(rest.substr(4));
            if (attr.empty()) {
                auto attrs = cards_.getAttrs(user, group);
                std::vector<card_sheet::Item> items;
                appendNumericSheet(items, attrs, sheetMaxima(attrs, &msg, user, group));
                for (auto& [k, e] : listStrAttrs(msg)) {
                    card_sheet::Item item;
                    item.kind = card_sheet::Kind::kFormula;
                    item.name = k;
                    item.fieldValue = e;
                    if (auto cv = evalComputedFormula(e, msg)) *item.fieldValue += "(=" + std::to_string(*cv) + ")";
                    items.push_back(std::move(item));
                }
                // items() is a view: the owning JSON must outlive the loop.
                // Chaining it on getValuesByName() leaves a dangling view in C++20.
                const auto values = cards_.getValuesByName(user, cards_.boundCard(user, group));
                for (const auto& [key, value] : values.items()) {
                    if (key.empty() || key.front() == '&' || value.is_number_integer()) continue;
                    card_sheet::Item item;
                    item.kind = card_sheet::Kind::kOther;
                    item.name = key;
                    item.fieldValue = value.dump();
                    items.push_back(std::move(item));
                }
                if (dndModeOn(msg)) for (auto& [k, v] : listDndSkills(msg)) {
                    bool present = false;
                    for (const auto& item : items) if (item.value && item.name == k) present = true;
                    if (present) continue;
                    card_sheet::Item item;
                    item.name = k;
                    item.kind = card_sheet::Kind::kSkill;
                    item.value = v;
                    items.push_back(std::move(item));
                }
                if (items.empty()) return i18n_.tr(loc, "card.empty", {{"nick", nick}});
                const auto buffs = listBuffs(msg);
                return withOfficialCard(loc, msg, showStSheet(loc, nick, std::move(items))
                    + (buffs.empty() ? "" : "\n" + i18n_.tr(loc, "buff.show", {{"nick", nick}, {"detail", joinAttrs(buffs)}})));
            }
            // SealDice compat: ".st show <数字>" → attributes ≥ N.
            if (isAllDigits(attr)) {
                int th = parseIntOr(attr, 0);
                std::map<std::string, int> hi;
                for (auto& [k, v] : cards_.getAttrs(user, group)) if (v >= th) hi[k] = v;
                if (hi.empty()) return i18n_.tr(loc, "card.empty", {{"nick", nick}});
                std::vector<card_sheet::Item> items;
                appendNumericSheet(items, hi, sheetMaxima(hi, &msg, user, group));
                return showStSheet(loc, nick, std::move(items));
            }
            // ".st show 力量 敏捷 …" → show several specific attributes.
            if (attr.find(' ') != std::string::npos) {
                std::map<std::string, int> picked;
                std::vector<std::pair<std::string, std::string>> typedPicked;
                std::istringstream iss(attr); std::string tk;
                while (iss >> tk) {
                    std::string canonical = CharacterCardStore::canonical(tk);
                    auto v = coc7rRule(msg, "skills") ? coc7rAttr(msg, tk) : cards_.getAttr(user, group, tk);
                    if (!v && dndModeOn(msg) && !isDndCardSpecialInput(tk)) v = dndSkillValue(msg, canonical);
                    if (v) picked[canonical] = *v;
                    else if (auto value = cards_.getValueByName(user, cards_.boundCard(user, group), tk))
                        typedPicked.emplace_back(tk, value->is_string() ? value->get<std::string>() : value->dump());
                }
                if (picked.empty() && typedPicked.empty()) return i18n_.tr(loc, "card.empty", {{"nick", nick}});
                std::vector<card_sheet::Item> items;
                appendNumericSheet(items, picked, sheetMaxima(picked, &msg, user, group));
                for (const auto& [key, value] : typedPicked) {
                    card_sheet::Item item;
                    item.kind = card_sheet::Kind::kOther;
                    item.name = key;
                    item.fieldValue = value;
                    items.push_back(std::move(item));
                }
                return showStSheet(loc, nick, std::move(items));
            }
            std::string canonical = CharacterCardStore::canonical(attr);
            auto v = coc7rRule(msg, "skills") ? coc7rAttr(msg, attr) : cards_.getAttr(user, group, attr);
            if (!v && dndModeOn(msg) && !isDndCardSpecialInput(attr)) v = dndSkillValue(msg, canonical);
            if (const int buff = v ? getBuff(msg, attr) : 0)
                return i18n_.tr(loc, "card.show_one", {{"nick", nick}, {"attr", attr},
                    {"val", std::to_string(*v + buff) + "[" + std::to_string(*v) + "]"}});
            if (v) return i18n_.tr(loc, "card.show_one",
                {{"nick", nick}, {"attr", attr}, {"val", std::to_string(*v)}});
            if (auto typed = cards_.getValueByName(user, cards_.boundCard(user, group), attr))
                return i18n_.tr(loc, "card.show_one", {{"nick", nick}, {"attr", attr},
                    {"val", typed->is_string() ? typed->get<std::string>() : typed->dump()}});
            const auto legacyExpression = getStrAttr(msg, canonical);
            if (!legacyExpression.empty()) return i18n_.tr(loc, "card.show_one",
                {{"nick", nick}, {"attr", attr}, {"val", legacyExpression}});
            return i18n_.tr(loc, "card.attr_missing", {{"attr", attr}});
        }
        if (lrest.rfind("del ", 0) == 0 || lrest == "del") {
            if (lockedW) return i18n_.tr(loc, "card.locked_w");
            const std::string named = trim(rest.substr(3));
            if (named.empty()) return i18n_.tr(loc, "card.st.usage");
            const auto erase = [&](const std::string& attr) {
                bool ok = false;
                if (dndModeOn(msg) && !isDndCardSpecialInput(attr)) {
                    const std::string skillKey = "dndskill:" + CharacterCardStore::canonical(attr);
                    ok = !getUserSetting(msg, skillKey).empty();
                    clearUserSetting(msg, skillKey);
                }
                ok = cards_.eraseAttr(user, group, attr) || ok;
                return clearLegacyExpressionSettings(msg, attr) || ok;
            };
            // 整段是一个属性名时只删这一项，否则按空格逐项删除。
            std::vector<std::string> deleted, missing;
            if (const auto attr = profileAttribute(msg, named); erase(attr)) deleted.push_back(attr);
            else {
                std::istringstream words(named);
                for (std::string word; words >> word;) {
                    const auto one = profileAttribute(msg, word);
                    (one != attr && erase(one) ? deleted : missing).push_back(one);
                }
            }
            std::string out;
            if (!deleted.empty()) out = i18n_.tr(loc, "card.attr_deleted", {{"nick", nick}, {"attr", joinNames(deleted)}});
            if (!missing.empty()) out += (out.empty() ? "" : "\n") + i18n_.tr(loc, "card.attr_missing", {{"nick", nick}, {"attr", joinNames(missing)}});
            return out;
        }
        // ".st export" → dump the card as a re-importable ".st 力量50 敏捷60 …" string.
        if (lrest == "export") {
            if (cards_.cardLocked(user, group, "r")) return i18n_.tr(loc, "card.locked_r");
            auto attrs = cards_.getAttrs(user, group);
            auto skills = dndModeOn(msg) ? listDndSkills(msg) : std::map<std::string, int>{};
            auto values = cards_.getValuesByName(user, cards_.boundCard(user, group));
            for (const auto& [key, expression] : listStrAttrs(msg)) {
                bool represented = false;
                for (const auto& [raw, value] : values.items())
                    if (raw.front() == '&' && CharacterCardStore::canonical(raw.substr(1)) == key) represented = true;
                if (!represented) values["&" + key] = expression;
            }
            for (const auto& [key, value] : skills) values[key] = value;
            if (values.empty()) return i18n_.tr(loc, "card.empty", {{"nick", nick}});
            std::string body;
            for (auto& [k, val] : attrs) { if (!body.empty()) body += " "; body += k + std::to_string(val); }
            for (auto& [k, val] : skills) { if (!body.empty()) body += " "; body += k + std::to_string(val); }
            bool typed = false;
            for (const auto& [key, value] : values.items())
                if (!value.is_number_integer() || key != CharacterCardStore::canonical(key)
                    || key.find_first_of(" =:|\t\r\n") != std::string::npos) typed = true;
            if (typed) body = "json " + values.dump();
            return i18n_.tr(loc, "card.export", {{"nick", nick}, {"body", body}});
        }
        // ".st fmt" → re-normalize attribute names via the synonym table (转卡).
        if (lrest == "fmt") {
            if (lockedW) return i18n_.tr(loc, "card.locked_w");
            const auto card = cards_.boundCard(user, group);
            const auto attrs = cards_.getValuesByName(user, card);
            for (const auto& [key, value] : attrs.items()) {
                if (key.front() == '&') continue;
                const auto canon = CharacterCardStore::canonical(key);
                bool conflict = false;
                for (const auto& [other, otherValue] : attrs.items())
                    if (other.front() != '&' && CharacterCardStore::canonical(other) == canon && otherValue != value) conflict = true;
                if (canon != key && !conflict) {
                    cards_.eraseAttrByName(user, card, key);
                    cards_.setValueByName(user, card, canon, value);
                }
            }
            return i18n_.tr(loc, "card.fmt_done", {{"nick", nick}});
        }

        // 到这里都是「写卡」路径：卡片被锁写（w）则统一拒绝（原版 strPcLockedWrite）。
        if (lockedW) return i18n_.tr(loc, "card.locked_w");

        // Lossless native export/import for expressions, text, floats and
        // structured attributes. Ordinary original `.st` notation is unchanged.
        if (lrest.rfind("json ", 0) == 0) {
            const auto values = json::parse(trim(rest.substr(5)), nullptr, false);
            if (!values.is_object() || values.size() > 256 || rest.size() > 65536)
                return i18n_.tr(loc, "card.st.usage");
            for (const auto& [key, value] : values.items())
                if (key.empty() || key.rfind("__", 0) == 0 || key.size() > 256
                    || (key[0] == '&' && (!value.is_string() || key.size() == 1)))
                    return i18n_.tr(loc, "card.st.usage");
            clearCardUserSettings(msg);
            cards_.replaceValuesByName(user, cards_.boundCard(user, group), values);
            return i18n_.tr(loc, "card.st.done", {{"nick", nick}, {"detail", values.dump()}, {"cnt", std::to_string(values.size())}});
        }

        // COC 武器映射: peel off "&<名>=<伤害式>" tokens — stored as a rollable
        // string (NOT rolled now) so ".r 手枪" rolls the damage each time. The
        // remaining tokens fall through to normal numeric attribute parsing.
        {
            std::map<std::string, std::string> weapons;
            std::string cleaned; std::istringstream iss(rest); std::string tok;
            while (iss >> tok) {
                if (tok.size() > 1 && tok[0] == '&') {
                    std::string body = tok.substr(1);
                    size_t eq = body.find_first_of("=:");
                    if (eq != std::string::npos && eq > 0 && eq + 1 < body.size()) {
                        weapons[body.substr(0, eq)] = body.substr(eq + 1);
                        continue;
                    }
                }
                if (!cleaned.empty()) cleaned += " ";
                cleaned += tok;
            }
            if (!weapons.empty()) {
                std::string detail;
                for (auto& [wn, we] : weapons) {
                    setCardExpression(msg, wn, we);
                    if (!detail.empty()) detail += " ";
                    detail += wn + "=" + we;
                }
                rest = cleaned;
                if (trim(rest).empty())
                    return i18n_.tr(loc, "card.weapon.set", {{"nick", nick}, {"detail", detail}});
            }
        }

        // Attribute entry: "力量50 敏捷60 hp-2 理智+1d3" ...
        // 各平台都记下改前数值，变化回执才能写出「旧 → 新」。上限只记真实上限，避免回退成当前值。
        const auto originalAttrs = cards_.getAttrs(user, group);
        std::map<std::string, int> capsBefore;
        for (const char* name : {"生命值", "理智", "魔法值"})
            if (auto cap = sheetCap(name, msg)) capsBefore[name] = *cap;
        std::map<std::string, int> skillBefore;
        std::map<std::string, std::string> formulaBefore;
        std::map<std::string, int> changes;
        std::map<std::string, std::string> formulaChanges;   // 公式属性（伤害加值）：存原文
        nlohmann::json hpInfoItems = nlohmann::json::array();   // 海豹 cmd=st 项：仅生命值增减
        std::string hpNote;                                      // DND：昏迷、死亡豁免失败
        std::map<std::string, std::string> strChanges;       // 关联/表达式属性：存原文

        // DND 钱币按最小单位（cp）统一结算，写回时按 pp/gp/ep/sp/cp
        // 标准面额分解。这样 `.st gp-1` 在金币不足时会自动从更高面额换开，
        // `.st cp+1` 也会把已有零钱规整为可读的面额组合，且总价值绝不为负。
        struct CoinUnit { const char* name; long long cp; };
        static constexpr std::array<CoinUnit, 5> DND_COINS{{
            {"铂金币", 1000}, {"金币", 100}, {"银金币", 50}, {"银币", 10}, {"铜币", 1}
        }};
        auto isDndCoin = [](const std::string& key) {
            for (const auto& coin : DND_COINS) if (key == coin.name) return true;
            return false;
        };
        auto applyDndCoinChange = [&](const std::string& key, int value, bool modifier) {
            long long totalCp = 0, oldTargetCp = 0, unitCp = 0;
            for (const auto& coin : DND_COINS) {
                long long old = cards_.getAttr(user, group, coin.name).value_or(0);
                if (old > 0) totalCp += old * coin.cp;
                if (key == coin.name) { oldTargetCp = (old > 0 ? old : 0) * coin.cp; unitCp = coin.cp; }
            }
            if (modifier) totalCp += static_cast<long long>(value) * unitCp;
            else totalCp = totalCp - oldTargetCp + static_cast<long long>(value > 0 ? value : 0) * unitCp;
            if (totalCp < 0) totalCp = 0;

            for (const auto& coin : DND_COINS) {
                const int old = cards_.getAttr(user, group, coin.name).value_or(0);
                const int next = static_cast<int>(totalCp / coin.cp);
                totalCp %= coin.cp;
                if (old != next) {
                    cards_.setAttr(user, group, coin.name, next);
                    changes[coin.name] = next;
                }
            }
        };

        // 自动卡面（仅 COC 类、非 DND 模式）：先记录三围(生命/理智/魔法)改动前的当前值+上限，
        // 应用改动后据「上限变化量」同步当前值（4/8 体质↑→5/9，而非重置满）。开关 dice.auto_card。
        // 上限取法同原版 maxOf：先显式上限/「max:」，再退 model.xml 的「最大X」衍生公式。
        struct VitalSnap { std::string canon; std::string zh; std::string maxName; std::optional<int> oldCur; std::optional<int> oldMax; };
        auto vitalMax = [&](const std::string& baseCanon, const std::string& maxName) -> std::optional<int> {
            if (auto m = attrMax(baseCanon, msg)) return m;
            return derivedAttr(msg, maxName);
        };
        std::vector<VitalSnap> vitalSnap;
        const bool autoCardOn = autoCardEnabled() && !dndModeOn(msg);
        if (autoCardOn) {
            // {当前值查询名, 显示名, 最大值衍生名}。查询名用「生命/理智/魔法」而非「生命值/理智/魔法值」：
            // 前者一步 canonical 到用户卡面真正使用的入口（与 .sn/.sc/.st hp 一致）；后者可能被某些
            // mod 的 model.xml 反向别名到「体力」等另一个键，导致读写到不同条目（实测踩过）。见 card_store kSyn。
            struct VK { const char* look; const char* zh; const char* mx; };
            const VK vk[] = {
                {"\xe7\x94\x9f\xe5\x91\xbd", "\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc", "\xe6\x9c\x80\xe5\xa4\xa7\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc"},  // 生命 / 生命值 / 最大生命值
                {"\xe7\x90\x86\xe6\x99\xba", "\xe7\x90\x86\xe6\x99\xba",             "\xe6\x9c\x80\xe5\xa4\xa7\xe7\x90\x86\xe6\x99\xba\xe5\x80\xbc"},  // 理智 / 理智 / 最大理智值
                {"\xe9\xad\x94\xe6\xb3\x95", "\xe9\xad\x94\xe6\xb3\x95\xe5\x80\xbc", "\xe6\x9c\x80\xe5\xa4\xa7\xe9\xad\x94\xe6\xb3\x95\xe5\x80\xbc"} };  // 魔法 / 魔法值 / 最大魔法值
            for (auto& v : vk) {
                std::string canon = CharacterCardStore::canonical(v.look);
                vitalSnap.push_back({canon, v.zh, v.mx, cards_.getAttr(user, group, canon), vitalMax(canon, v.mx)});
            }
        }

        const std::string& p = rest;
        size_t i = 0;
        while (i < p.size()) {
            while (i < p.size() && (p[i] == ' ' || p[i] == '|' || p[i] == '&')) ++i;  // & = 青果/海豹前缀，忽略
            if (i >= p.size()) break;
            // attribute name = run until a digit / sign / separator
            size_t nameStart = i;
            while (i < p.size()) {
                char c = p[i];
                if (std::isdigit(static_cast<unsigned char>(c)) ||
                    c == '+' || c == '-' || c == '=' || c == ':' || c == ' ' || c == '|') break;
                // 「隐匿*0.5:0」：半个熟练，倍率是名称的一部分。
                if (c == '*' && i > nameStart) {
                    const size_t end = p.find_first_not_of("0123456789.", i + 1);
                    if (end != std::string::npos && end > i + 1 && (p[end] == ':' || p[end] == '=')) { i = end; break; }
                }
                // 「力量*2」「力量/2」：在现有数值上乘除。
                if ((c == '*' || c == '/') && i > nameStart && roll_command::amountEnd(p, i + 1, true) > i + 1) break;
                ++i;
            }
            const size_t nameEnd = i;
            std::string attr = profileAttribute(msg, p.substr(nameStart, nameEnd - nameStart));
            if (attr.empty()) { ++i; continue; }
            // 名称与运算符、数值之间可以有空格：「hp -1d4」「侦查 40」。
            if (const size_t op = p.find_first_not_of(' ', i); op != std::string::npos && op > i
                && std::string("+-=:0123456789").find(p[op]) != std::string::npos) i = op;
            const bool assigned = i < p.size() && (p[i] == '=' || p[i] == ':');
            while (i < p.size() && (p[i] == '=' || p[i] == ':')) ++i;
            if (assigned) while (i < p.size() && p[i] == ' ') ++i;
            bool modifier = false; int sign = 1;
            char scale = 0;
            if (i < p.size() && (p[i] == '+' || p[i] == '-')) {
                modifier = true; if (p[i] == '-') sign = -1; ++i;
                while (i < p.size() && p[i] == '=') ++i;   // hp+=1d4
            } else if (!assigned && i < p.size() && (p[i] == '*' || p[i] == '/')) {
                scale = p[i++];
            }
            while (modifier && i < p.size() && p[i] == ' ') ++i;
            std::optional<int> computed;
            // 关联/表达式属性：值以引号开头（'dex+1'），或以字母/中文开头的属性引用
            // 算式（敏捷+1）——把整段当表达式存为字符串属性，读取时按引用的属性求值。
            // 'd'+数字 仍当骰子（交给下方数字路径），如 .st x=d4。
            {
                char c0 = (i < p.size() && !scale) ? p[i] : '\0';
                bool quoted = (c0 == '\'' || c0 == '"');
                bool attrRef = false;
                if (!quoted && c0 != '\0' && !std::isdigit(static_cast<unsigned char>(c0))) {
                    unsigned char uc = static_cast<unsigned char>(c0);
                    bool diceLike = (uc == 'd' || uc == 'D') && (i + 1 < p.size())
                                    && std::isdigit(static_cast<unsigned char>(p[i + 1]));
                    if (!diceLike && uc != '(' && (uc >= 0x80 || std::isalpha(uc))) attrRef = true;
                }
                if (quoted || attrRef) {
                    std::string expr;
                    if (quoted) { char q = c0; ++i; size_t s = i;
                        while (i < p.size() && p[i] != q) ++i;
                        expr = p.substr(s, i - s); if (i < p.size()) ++i; }
                    else { size_t s = i;
                        while (i < p.size() && p[i] != ' ' && p[i] != '|') ++i;
                        expr = p.substr(s, i - s); }
                    expr = trim(expr);
                    if (modifier && !quoted && !assigned && !isFormulaAttr(CharacterCardStore::canonical(attr))) {
                        // 「hp+力量」「力量-min(3,5)」：按当前数值算出增减量。
                        const auto amount = cardChange(msg, expr, sign < 0);
                        if (!amount) return i18n_.tr(loc, "dice.check.bad_expression", {{"expr", attr + (sign < 0 ? "-" : "+") + expr}});
                        computed = *amount;
                    } else if (!expr.empty()) {
                        std::string scanon = CharacterCardStore::canonical(attr);
                        std::string full = (modifier && sign < 0 ? "-" : "") + expr;
                        cards_.eraseAttr(msg.senderId, cardScope(msg), scanon);  // 清掉同名数值，避免歧义
                        setStrAttr(msg, scanon, full);
                        strChanges[scanon] = full;
                    }
                    if (!computed) continue;
                }
            }
            size_t valStart = i;
            // 数字、骰子、括号与运算符；「敏捷55dex55」的 dex 属于下一项。
            if (!computed) i = roll_command::amountEnd(p, i, modifier);
            std::string valTok = computed ? std::to_string(*computed) : p.substr(valStart, i - valStart);
            if (valTok.empty()) continue;
            // 公式属性（伤害加值 DB）：存投掷公式原文，不摇成数。.st db=+1d4 带 + 不报错。
            if (std::string fcanon = CharacterCardStore::canonical(attr); isFormulaAttr(fcanon)) {
                std::string formula = (modifier && sign < 0 ? "-" : "") + valTok;   // 去掉前导 +，保留 -
                const std::string previous = getFormulaAttr(msg, fcanon);
                setFormulaAttr(msg, fcanon, formula);
                setUserSetting(msg, "attrfauto:" + fcanon, "0");   // 手动录入 → 关自动，优先保留
                setFormulaAuto(msg, fcanon, false);
                if (!previous.empty() && previous != formula) formulaBefore[fcanon] = previous;
                formulaChanges[fcanon] = formula;
                continue;
            }
            // 与原版 Dice! 一样把原数值和后面的内容接成一条算式，从左到右计算：
            // 「hp-1d6+2」先减 1d6 再加 2，「hp-20+5」共减 15，「hp-(1d6+2)」才是减整段。
            const bool diceValue = valTok.find_first_of("dD(") != std::string::npos;
            std::optional<int> evaluated = computed;
            if (scale) {
                const int old = cards_.getAttr(user, group, attr).value_or(0);
                evaluated = cardChange(msg, "(" + std::to_string(old) + ")" + scale + valTok, false);
                if (!evaluated) return i18n_.tr(loc, "dice.check.bad_expression", {{"expr", attr + scale + valTok}});
            } else if (!evaluated) evaluated = cardChange(msg, valTok, sign < 0);
            if (!evaluated && diceValue) continue;
            int value = evaluated ? *evaluated : sign * parseIntOr(valTok, 0);
            std::string key = CharacterCardStore::canonical(attr);
            // Keep DND ability labels stable in replies even when another active
            // rule pack has registered a different global alias for the same word.
            if (dndModeOn(msg)) if (auto ability = dndAbilityName(attr)) key = *ability;
            // 「力量*:16」：录入属性，同时标记这项豁免熟练。
            if (const auto mark = attr.find('*'); mark != std::string::npos && dndModeOn(msg)) if (auto ability = dndAbilityName(attr.substr(0, mark))) {
                for (const auto& [other, bonus] : listDndSkills(msg))
                    if (other.starts_with(*ability + "豁免*")) { clearUserSetting(msg, "dndskill:" + other); cards_.eraseAttr(user, group, other); }
                setUserSetting(msg, "dndskill:" + *ability + "豁免" + attr.substr(mark), "0");
                attr = key = *ability;
            }
            // Optional "/<max>" companion: ".st hp4/10" / "生命值13/13" stores the
            // cap so .sn can render "<cur>/<max>". (Common in 车卡 tool output.)
            if (i < p.size() && p[i] == '/' && !scale) {
                ++i; size_t ms = i;
                while (i < p.size() && (std::isdigit((unsigned char)p[i]) || p[i] == 'd' || p[i] == 'D')) ++i;
                std::string maxTok = p.substr(ms, i - ms);
                if (!maxTok.empty()) {
                    int mx;
                    if (maxTok.find('d') != std::string::npos || maxTok.find('D') != std::string::npos) {
                        auto rr = rollFor(msg, maxTok); mx = rr.ok() ? rr.modifiedTotal : parseIntOr(maxTok, 0);
                    } else mx = parseIntOr(maxTok, 0);
                    setUserSetting(msg, "max:" + key, std::to_string(mx));
                }
            }
            // 生命值上限夹取 + 临时生命值（护盾）——受击优先扣临时，溢出再扣真实，
            // 且真实血量不小于 0、不超过上限；治疗/设值同样夹在 [0, 上限]。
            static const std::string HP_CANON = "\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc";       // 生命值
            static const std::string HPTEMP_CANON = "\xe4\xb8\xb4\xe6\x97\xb6\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc";  // 临时生命值
            if (key == HP_CANON) {
                int curHp = cards_.getAttr(user, group, HP_CANON).value_or(0);
                const auto hpmaxOpt = sheetCap(HP_CANON, msg);   // 没有录入体质、体型时没有上限
                if (modifier && value < 0) {                     // 受击：护盾先扛
                    int dmg = -value;
                    int temp = cards_.getAttr(user, group, HPTEMP_CANON).value_or(0);
                    int fromTemp = temp >= dmg ? dmg : temp;
                    if (fromTemp > 0) {
                        int nt = temp - fromTemp;
                        cards_.setAttr(user, group, HPTEMP_CANON, nt);
                        changes[HPTEMP_CANON] = nt;
                    }
                    int nv = curHp - (dmg - fromTemp);
                    if (dndModeOn(msg)) hpNote = dndDamageNote(loc, msg, curHp, dmg - fromTemp, hpmaxOpt);
                    if (nv < 0) nv = 0;
                    cards_.setAttr(user, group, HP_CANON, nv);
                    changes[key] = nv;
                    hpInfoItems.push_back({{"attr", "hp"}, {"isInc", false}, {"modExpr", valTok},
                        {"type", "mod"}, {"valOld", curHp}, {"valNew", nv}});
                } else {                                         // 设值/治疗：夹 [0, 上限]
                    int nv = modifier ? curHp + value : value;
                    if (nv < 0) nv = 0;
                    if (hpmaxOpt && nv > *hpmaxOpt) nv = *hpmaxOpt;
                    cards_.setAttr(user, group, HP_CANON, nv);
                    changes[key] = nv;
                    if (nv > 0 && dndModeOn(msg)) for (const char* counter : {"dssuccess", "dsfail"}) cards_.eraseAttr(user, group, counter);
                    if (modifier)
                        hpInfoItems.push_back({{"attr", "hp"}, {"isInc", value >= 0}, {"modExpr", valTok},
                            {"type", "mod"}, {"valOld", curHp}, {"valNew", nv}});
                }
                continue;
            }
            if (isDndCoin(key)) {
                applyDndCoinChange(key, value, modifier);
                continue;
            }
            // DND 的技能检定加值与六项属性值分区保存。技能曾被录在普通卡
            // 属性中的旧数据仍可由 dndSkillValue 读取；一旦修改即迁移到独立 dndskill: 键。
            if (dndModeOn(msg) && !isDndCardSpecialInput(attr)) {
                const auto previousSkill = dndSkillValue(msg, key);
                int newVal = modifier ? previousSkill.value_or(0) + value : value;
                if (previousSkill) skillBefore[key] = *previousSkill;
                if (const auto mark = key.find('*'); mark != std::string::npos)   // 熟练倍率只保留最后一次录入的
                    for (const auto& [other, bonus] : listDndSkills(msg))
                        if (other != key && other.starts_with(key.substr(0, mark + 1))) { clearUserSetting(msg, "dndskill:" + other); cards_.eraseAttr(user, group, other); }
                setUserSetting(msg, "dndskill:" + key, std::to_string(newVal));
                cards_.eraseAttr(user, group, key); // remove legacy same-name skill to avoid split ambiguity
                changes["技能." + key] = newVal;
                continue;
            }
            int newVal = modifier ? cards_.getAttr(user, group, attr).value_or(0) + value : value;
            if (key == HPTEMP_CANON && newVal < 0) newVal = 0;   // 临时血量不为负
            if (key == CharacterCardStore::canonical("\xe7\x90\x86\xe6\x99\xba") && coc7rRule(msg, "sanity"))   // 理智
                newVal = (std::clamp)(newVal, 0, coc7rAttr(msg, "最大理智").value_or(99));
            cards_.setAttr(user, group, attr, newVal);
            changes[key] = newVal;
        }
        if (changes.empty() && formulaChanges.empty() && strChanges.empty()) return i18n_.tr(loc, "card.st.usage");
        static const std::string skillKeyPrefix = "技能.";
        std::vector<card_sheet::Item> edited;
        auto changedItem = [&](std::string key, int value) {
            card_sheet::Item item;
            item.value = value;
            if (key.rfind(skillKeyPrefix, 0) == 0) {
                item.name = key.substr(skillKeyPrefix.size());
                item.kind = card_sheet::Kind::kSkill;
                if (auto it = skillBefore.find(item.name); it != skillBefore.end()) item.before = it->second;
            } else {
                item.name = std::move(key);
                item.kind = card_sheet::classify(item.name);
            }
            if (!item.before)
                if (auto it = originalAttrs.find(item.name); it != originalAttrs.end()) item.before = it->second;
            if (auto cap = sheetCap(item.name, msg)) item.maximum = *cap;
            if (auto old = capsBefore.find(item.name); old != capsBefore.end()) item.beforeMaximum = old->second;
            edited.push_back(std::move(item));
        };
        for (const auto& [key, value] : changes) changedItem(key, value);
        for (const auto& [key, formula] : formulaChanges) {
            card_sheet::Item item;
            item.kind = card_sheet::Kind::kFormula;
            item.name = key;
            item.literal = formulaBefore.count(key)
                ? key + ":" + formulaBefore[key] + " → " + formula
                : key + ":" + formula;
            edited.push_back(std::move(item));
        }
        for (const auto& [key, expression] : strChanges) {
            card_sheet::Item item;
            item.kind = card_sheet::Kind::kFormula;
            item.literal = key + "=" + expression;
            if (auto value = evalComputedFormula(expression, msg))
                item.literal += "(=" + std::to_string(*value) + ")";
            edited.push_back(std::move(item));
        }
        // 自动卡面：基础属性(体质/体型/意志/克苏鲁神话)变化 → 重算三围上限，并按「上限变化量」
        // 同步当前值（用户本次没显式改的才动）。连带变化收进同一张回执，不再另起一句。
        std::vector<card_sheet::Item> derived;
        if (autoCardOn && touchesVital(changes)) {
            for (auto& vs : vitalSnap) {
                if (changes.count(vs.canon)) continue;        // 本次显式改了 → 尊重用户输入
                auto newMax = vitalMax(vs.canon, vs.maxName);
                if (!newMax) continue;                         // 该规则无此衍生（非 COC）→ 跳过
                std::optional<int> newCur;
                // 理智的上限 99−克苏鲁神话只是天花板：初始值等于意志（原版 mVariableCOC7「理智=&意志」，
                // Keeper Companion p.85 同），神话增长只压低超出上限的部分，不按差值扣当前值。
                const bool isSan = vs.canon == CharacterCardStore::canonical("\xe7\x90\x86\xe6\x99\xba");
                if (!vs.oldCur) {
                    newCur = *newMax;                          // 首次可推导 → 落地为满值
                    if (isSan) {
                        auto pow = cards_.getAttr(user, group, "\xe6\x84\x8f\xe5\xbf\x97");   // 意志
                        if (!pow || *pow <= 0) continue;
                        newCur = (std::min)(*pow, *newMax);
                    }
                } else if (isSan) {
                    if (*vs.oldCur <= *newMax) continue;       // 未超新上限 → 不动
                    newCur = *newMax;
                } else if (vs.oldMax && *vs.oldMax != *newMax) {
                    int v = *vs.oldCur + (*newMax - *vs.oldMax);   // 上限变了 → 当前按差值同步
                    if (v < 0) v = 0; if (v > *newMax) v = *newMax; // 夹 [0,新上限]（避开 windows.h max 宏）
                    newCur = v;
                } else {
                    continue;                                  // 上限没变且已有当前值 → 无需调整
                }
                if (newCur == vs.oldCur) continue;             // 实际没变 → 不汇报
                cards_.setAttr(user, group, vs.canon, *newCur);
                card_sheet::Item item;
                item.name = vs.zh;
                item.kind = card_sheet::classify(vs.zh);
                item.derived = true;
                item.value = *newCur;
                item.before = vs.oldCur;
                if (auto cap = sheetCap(vs.canon, msg)) item.maximum = *cap;
                if (auto old = capsBefore.find(vs.canon); old != capsBefore.end()) item.beforeMaximum = old->second;
                derived.push_back(std::move(item));
            }
        }
        // 伤害加值(DB) 自动计算。力量/体型有变、且 DB 非手动、本次未显式录 DB 时，
        // 按 STR+SIZ 查表算 DB 存为公式属性（手动录入的自定义 DB 优先，不覆盖）。
        {
            static const std::string DB = "\xe4\xbc\xa4\xe5\xae\xb3\xe5\x8a\xa0\xe5\x80\xbc";   // 伤害加值
            std::string cs = CharacterCardStore::canonical("\xe5\x8a\x9b\xe9\x87\x8f");   // 力量
            std::string cz = CharacterCardStore::canonical("\xe4\xbd\x93\xe5\x9e\x8b");   // 体型
            bool touched = changes.count(cs) || changes.count(cz);
            bool dbManual = !getFormulaAttr(msg, DB).empty() && !formulaAuto(msg, DB);
            if (touched && !formulaChanges.count(DB) && !dbManual) {
                auto sv = cards_.getAttr(user, group, "\xe5\x8a\x9b\xe9\x87\x8f");
                auto zv = cards_.getAttr(user, group, "\xe4\xbd\x93\xe5\x9e\x8b");
                if (sv && zv) {
                    std::string oldDb = getFormulaAttr(msg, DB);
                    std::string dbf = coc7DamageBonus(*sv + *zv);
                    setFormulaAttr(msg, DB, dbf);
                    setUserSetting(msg, "attrfauto:" + DB, "1");
                    setFormulaAuto(msg, DB, true);
                    if (dbf != oldDb) {
                        card_sheet::Item item;
                        item.kind = card_sheet::Kind::kFormula;
                        item.derived = true;
                        item.literal = oldDb.empty() ? DB + ":" + dbf : DB + ":" + oldDb + " → " + dbf;
                        derived.push_back(std::move(item));
                    }
                }
            }
        }
        edited.insert(edited.end(), std::make_move_iterator(derived.begin()), std::make_move_iterator(derived.end()));
        for (auto& item : hpInfoItems)
            addCommandInfoItem("st", dndModeOn(msg) ? "dnd5e" : "coc7", displayNameRaw(msg), std::move(item));
        const std::string editedCount = std::to_string(edited.size());
        const std::string fdetail = renderSheet(loc, std::move(edited), card_sheet::Mode::kDelta);
        std::string reply = i18n_.tr(loc, "card.st.done", {{"nick", nick}, {"detail", fdetail}, {"cnt", editedCount}});
        const auto baseReceipt = reply;
        if (!hpNote.empty()) reply += "\n" + hpNote;
        maybeAutoSn(msg);   // .sn auto：属性变化后实时刷新群名片
        std::optional<std::string> compactBody;
        if (msg.platform == "qq_official" && formulaChanges.empty() && strChanges.empty()
            && !changes.empty() && changes.size() <= 12 && beforeAllChanged(originalAttrs, changes)
            && baseReceipt == I18n::interpolate(i18n_.getDefault(loc, "card.st.done"), {{"nick", nick}, {"detail", fdetail}}))
            compactBody = trim(reply.substr(baseReceipt.size()));
        return withOfficialCard(loc, msg, std::move(reply), originalAttrs, changes, std::move(compactBody));
    }

    static bool beforeAllChanged(const std::map<std::string, int>& before, const std::map<std::string, int>& changes) {
        for (const auto& [key, value] : changes) {
            const auto it = before.find(key);
            if (it != before.end() && it->second == value) return false;
        }
        return true;
    }

    static std::string joinAttrs(const std::map<std::string, int>& attrs) {
        std::ostringstream s;
        bool first = true;
        for (const auto& [k, v] : attrs) {
            if (!first) s << " ";
            s << k << ":" << v;
            first = false;
        }
        return s.str();
    }

    card_sheet::Labels sheetLabels(Locale loc) const {
        return card_sheet::translatedLabels([&](const char* key) { return i18n_.tr(loc, key); });
    }
    std::string showStSheet(Locale loc, const std::string& nick, std::vector<card_sheet::Item> items) const {
        I18n::Args args{{"nick", nick}};
        if (I18n::outboundPresentationStyle() == PresentationStyle::kVisual
            && I18n::outboundPreferredOutput() == ContentFormat::kMarkdown) {
            card_sheet::Options options{card_sheet::Mode::kFull, true, i18n_.tr(loc, "card.sheet.value")};
            const auto table = card_sheet::formatSheet(std::move(items), sheetLabels(loc), options);
            I18n::putFragment(args, "detail", {"\n" + table + "\n", ContentFormat::kMarkdown});
        } else {
            args["detail"] = renderSheet(loc, std::move(items), card_sheet::Mode::kFull);
        }
        return i18n_.tr(loc, "card.show", args);
    }
    std::string renderSheet(Locale loc, std::vector<card_sheet::Item> items, card_sheet::Mode mode) const {
        card_sheet::Options options;
        options.mode = mode;
        options.bars = mode == card_sheet::Mode::kFull
            && I18n::outboundPresentationStyle() == PresentationStyle::kVisual;
        return card_sheet::formatSheet(std::move(items), sheetLabels(loc), options);
    }
    // 人物卡展示用的上限：显式上限、max: 设置、衍生公式。不把「公式失败时回退到当前值」当成上限。
    std::optional<int> sheetCap(const std::string& canon, const Message& msg) const {
        for (const auto& name : explicitMaxNamesFor(canon))
            if (auto value = cards_.getAttr(msg.senderId, cardScope(msg), name)) return value;
        const std::string stored = getUserSetting(msg, "max:" + canon);
        if (!stored.empty()) { try { return std::stoi(stored); } catch (...) {} }
        std::string formula;
        {
            std::shared_lock<std::shared_mutex> lock(rulesLock());
            const auto it = computedRegistry().find(canon);
            if (it == computedRegistry().end()) return std::nullopt;
            formula = it->second;
        }
        return evalComputedFormula(formula, msg);
    }
    std::map<std::string, int> sheetMaxima(const std::map<std::string, int>& attrs,
                                           const Message* viewer, const std::string& user,
                                           const std::string& scope) const {
        std::map<std::string, int> maxima;
        auto explicitMax = [&](const std::string& canon) -> std::optional<int> {
            for (const auto& name : explicitMaxNamesFor(canon)) {
                if (auto it = attrs.find(CharacterCardStore::canonical(name)); it != attrs.end()) return it->second;
                if (auto it = attrs.find(name); it != attrs.end()) return it->second;
            }
            return std::nullopt;
        };
        if (auto cap = explicitMax("生命值")) maxima["生命值"] = *cap;
        else if (auto con = attrs.find("体质"), siz = attrs.find("体型");
                 con != attrs.end() && siz != attrs.end())
            maxima["生命值"] = (con->second + siz->second) / 10;
        if (auto cap = explicitMax("理智")) maxima["理智"] = *cap;
        else if (attrs.count("理智")) {
            int mythos = 0;
            if (auto it = attrs.find("克苏鲁神话"); it != attrs.end()) mythos = it->second;
            maxima["理智"] = (std::max)(0, 99 - mythos);
        }
        if (auto cap = explicitMax("魔法值")) maxima["魔法值"] = *cap;
        else if (auto pow = attrs.find("意志"); pow != attrs.end())
            maxima["魔法值"] = pow->second / 5;
        if (viewer && viewer->senderId == user && cardScope(*viewer) == scope)
            for (const char* name : {"生命值", "理智", "魔法值"})
                if (auto cap = sheetCap(name, *viewer)) maxima[name] = *cap;
        return maxima;
    }
    void appendNumericSheet(std::vector<card_sheet::Item>& items,
                            const std::map<std::string, int>& attrs,
                            const std::map<std::string, int>& maxima) const {
        static const std::string HP = "生命值";
        static const std::string TEMP = "临时生命值";
        int shield = 0;
        if (auto it = attrs.find(TEMP); it != attrs.end()) shield = it->second;
        bool sawHp = false;
        for (const auto& [name, value] : attrs) {
            if (name == TEMP) continue;
            card_sheet::Item item;
            item.name = name;
            item.kind = card_sheet::classify(name);
            item.value = value;
            if (name == HP) {
                sawHp = true;
                item.value = value + shield;
                item.shield = shield;
            }
            if (auto cap = maxima.find(name); cap != maxima.end()) item.maximum = cap->second;
            items.push_back(std::move(item));
        }
        if (shield > 0 && !sawHp) {
            card_sheet::Item item;
            item.name = TEMP;
            item.kind = card_sheet::Kind::kVital;
            item.value = shield;
            items.push_back(std::move(item));
        }
    }

    // ─── .sc — sanity check ──────────────────────────────────

    #include "coc7_sanity.inc"
    #include "coc_options.inc"
    #include "table_dice.inc"
    #include "team_commands.inc"

    std::optional<std::string> tryHandleSC(Locale loc, const Message& msg,
                                           const std::string& cmd) {
        if (toLower(cmd).rfind("sc", 0) != 0) return std::nullopt;
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        if (coc7rRule(msg, "sanity")) {
            try { return coc7rSanityCheck(loc, msg, trim(cmd.substr(2))); }
            catch (const Coc7rRollError& e) { return i18n_.tr(loc,"dice.error.roll",{{"error",e.what()}}); }
        }
        std::string rest = trim(cmd.substr(2));
        const auto subcommand = toLower(rest);
        if (subcommand == "day" || subcommand == "day off" || subcommand == "show")
            return coc7DayCommand(loc, msg, subcommand);

        // `--half`、`--cap=5`：损失减半（向上取整）、损失上限。
        bool half = false;
        int cap = -1;
        for (size_t at; (at = rest.find("--")) != std::string::npos && (at == 0 || rest[at - 1] == ' ');) {
            const auto end = rest.find(' ', at);
            const auto option = toLower(rest.substr(at, end == std::string::npos ? end : end - at));
            if (option == "--half") half = true;
            else if (option.starts_with("--cap=") && isAllDigits(option.substr(6))) cap = parseIntOr(option.substr(6), -1);
            else return i18n_.tr(loc, "card.sc.usage");
            rest = trim(rest.substr(0, at) + (end == std::string::npos ? "" : rest.substr(end)));
        }
        // `.sc(5) 1/1d6`：指定出目。
        std::optional<int> fixedSan;
        if (auto parsed = parseCheckRollOverride(rest); parsed.present && parsed.valid && isFixedRollPreview(parsed)) {
            if (!isAllDigits(parsed.expression)) return i18n_.tr(loc, "card.sc.usage");
            fixedSan = parseIntOr(parsed.expression, 0);
            if (*fixedSan < 1 || *fixedSan > 100) return i18n_.tr(loc, "dice.check.preview_range");
            rest = trim(parsed.rest);
        }

        // Bonus/penalty sanity (青果/海豹 ".sc b ..." / ".scb ..."): leading b/p[count].
        int scBp = 0; char scBpType = 0;
        if (!rest.empty() && (rest[0] == 'b' || rest[0] == 'p' || rest[0] == 'B' || rest[0] == 'P')) {
            size_t k = 1; std::string num;
            while (k < rest.size() && std::isdigit(static_cast<unsigned char>(rest[k]))) num += rest[k++];
            char nx = (k < rest.size()) ? rest[k] : ' ';
            if (nx == ' ' || nx == '/' || std::isdigit(static_cast<unsigned char>(nx))) {
                scBpType = static_cast<char>(std::tolower(static_cast<unsigned char>(rest[0])));
                scBp = num.empty() ? 1 : parseIntOr(num, 1);
                if (scBp < 1) scBp = 1; if (scBp > 9) scBp = 9;
                rest = trim(rest.substr(k));
            }
        }

        // 海豹的 `.sc 1d6` 只写失败损失，成功不扣。
        if (!rest.empty() && rest.find('/') == std::string::npos && expressionOrder(msg).front() == "dicescript"
            && (std::isdigit(static_cast<unsigned char>(rest[0])) || std::tolower(static_cast<unsigned char>(rest[0])) == 'd'))
            rest = "0/" + rest;
        if (rest.empty() || rest.find('/') == std::string::npos)
            return i18n_.tr(loc, "card.sc.usage");

        // "succ/fail [san]"
        std::string costPart = rest, sanArg;
        if (auto sp = rest.find(' '); sp != std::string::npos) {
            costPart = trim(rest.substr(0, sp));
            sanArg = trim(rest.substr(sp + 1));
        }
        std::string sucExpr = trim(costPart.substr(0, costPart.find('/')));
        std::string failExpr = trim(costPart.substr(costPart.find('/') + 1));
        if (sucExpr.empty() || failExpr.empty()) return i18n_.tr(loc, "card.sc.usage");

        const std::string user = msg.senderId;
        const std::string group = cardScope(msg);
        const std::string nick = displayName(msg);
        const auto before = cards_.snapshot(user, cards_.boundCard(user, group));

        int san; bool fromCard = false, fromPow = false;
        if (!sanArg.empty() && !isAllDigits(sanArg)) return i18n_.tr(loc, "card.sc.usage");
        if (!sanArg.empty() && isAllDigits(sanArg)) {
            san = parseIntOr(sanArg, -1);
        } else {
            auto v = cards_.getAttr(user, group, "理智");
            // 卡上没录理智时按意志计（原版 mVariableCOC7「理智=&意志」），检定后落地。
            if (!v) { v = cards_.getAttr(user, group, "意志"); fromPow = v.has_value(); }
            if (!v) return i18n_.tr(loc, "card.sc.no_san");
            san = *v; fromCard = true;
        }
        if (san == 0) return coc7SanityText(loc, "permanent");
        if (san < 0 || san > 99) return i18n_.tr(loc, "card.sc.invalid_san");
        if (fromCard && cards_.cardLocked(user, group, "w")) return i18n_.tr(loc, "card.locked_w");
        if (fromCard && !before) return coc7SanityText(loc, "conflict");

        int res; std::string bpDetail;
        if (fixedSan) {
            res = *fixedSan;
        } else if (scBpType) {
            res = rollBonusPenalty(scBp, scBpType == 'b', loc, bpDetail);
        } else {
            auto roll = engine_.roll("1d100");
            if (!roll.ok()) return i18n_.tr(loc, "dice.error.roll", {{"error", roll.error}});
            res = roll.modifiedTotal;
        }
        SuccessLevel lv = rollSuccessLevel(res, san, getCocRule(msg));

        int loss = 0;
        std::string legacyChange;
        if (lv == SuccessLevel::kFumble) {
            // Fumble = maximum possible loss of the failure expression.
            auto m = maxOfSimpleExpr(failExpr);
            if (!m) {   // 每颗骰子都取最大面
                const auto highest = onedice::eval(failExpr, 100, [](long long faces) { return faces; });
                if (highest.ok && highest.value >= 0 && highest.value <= 1000000) m = static_cast<int>(highest.value);
            }
            const auto fallback = m ? DiceResult{} : rollFor(msg, failExpr);
            if (!m && !fallback.ok()) return rollError(loc, fallback.error);
            loss = m ? *m : fallback.modifiedTotal;
            legacyChange = "Max{" + failExpr + "}=" + std::to_string(loss);
        } else if (lv == SuccessLevel::kFailure) {
            const auto cost = rollFor(msg, failExpr);
            if (!cost.ok()) return rollError(loc, cost.error);
            loss = cost.modifiedTotal;
            legacyChange = cost.formattedOutput;
        } else {
            const auto cost = rollFor(msg, sucExpr);
            if (!cost.ok()) return rollError(loc, cost.error);
            loss = cost.modifiedTotal;
            legacyChange = cost.formattedOutput;
        }

        if (loss < 0) return coc7SanityText(loc, "invalid_loss");
        const bool hardened = fromCard && mythosHardeningOn(msg) && mythosHardened(msg, before->data);
        const int fullLoss = loss;
        if (half || hardened) loss = (loss + 1) / 2;
        if (cap >= 0) loss = (std::min)(loss, cap);
        loss = (std::min)(loss, san);
        const int finalSan = san - loss;
        auto day = fromCard ? coc7Day(msg, before->data) : json::object();
        if (!day.empty()) day["loss"] = (std::min)(1000000, day["loss"].get<int>() + loss);
        auto notice = coc7InsanityNotice(loc, msg, finalSan, loss, fromCard, day);
        if (hardened && fullLoss > loss) notice = "\n" + i18n_.tr(loc, "card.mh.effect", {{"full", std::to_string(fullLoss)}, {"loss", std::to_string(loss)}}) + notice;
        if (fromCard && (loss != 0 || fromPow) && !coc7SaveDay(msg, *before, day, finalSan, hardened))
            return coc7SanityText(loc, "conflict");

        addCommandInfoItem("sc", "coc7", displayNameRaw(msg),
            {{"outcome", res}, {"exprs", nlohmann::json::array({"D100", sucExpr, failExpr})},
             {"rank", sealRank(lv)}, {"sanOld", san}, {"sanNew", finalSan}},
            {{"cocRule", getCocRule(msg)}});

        const char* gradeKey =
            (lv == SuccessLevel::kFumble) ? "dice.level.fumble" :
            (lv == SuccessLevel::kFailure) ? "dice.level.failure" : "dice.level.regular";

        auto args = outcomeArgs(nick, "理智", "", bpDetail.empty() ? "1D100=" + std::to_string(res) : bpDetail,
            res, san, i18n_.trFragment(loc, levelKey(lv)));
        args["res"] = std::to_string(res);
        args.insert({{"san", std::to_string(san)},
            {"loss", std::to_string(loss)}, {"final", std::to_string(finalSan)}});
        I18n::putFragment(args, "grade", i18n_.trFragment(loc, gradeKey));
        if (auto reply = outcomeCandidates(loc, "sanity", replyGrade(lv), args, loss == 0 ? "noloss" : "")) return *reply + notice;
        const std::string nativeKey = loss == 0 ? "card.sc.result_noloss" : "card.sc.result";
        if (!i18n_.hasConfigured(loc, nativeKey) && i18n_.hasConfigured(loc, "dice.compat.sanity.result")) {
            auto legacyArgs = args;
            legacyArgs["res"] = args["roll"] + "/" + std::to_string(san);
            legacyArgs["rank"] = std::to_string(static_cast<int>(lv));
            legacyArgs["change"] = legacyChange;
            return i18n_.tr(loc, "dice.compat.sanity.result", legacyArgs) + notice;
        }
        return i18n_.tr(loc, nativeKey, args) + notice;
    }

    /// Maximum value of a simple expression ("N", "NdM", "NdM±K"); nullopt otherwise.
    static std::optional<int> maxOfSimpleExpr(const std::string& e) {
        std::smatch m;
        static const std::regex reDice(R"(^(\d*)[dD](\d+)([+-]\d+)?$)");
        if (std::regex_match(e, m, reDice)) {
            const int n = m[1].str().empty() ? 1 : parseIntOr(m[1].str(), -1);
            const int s = parseIntOr(m[2].str(), -1);
            const int mod = m[3].matched ? parseIntOr(m[3].str(), (std::numeric_limits<int>::min)()) : 0;
            if (n < 1 || s < 1 || mod == (std::numeric_limits<int>::min)()) return std::nullopt;
            const auto total = int64_t(n) * s + mod;
            if (total < 0 || total > (std::numeric_limits<int>::max)()) return std::nullopt;
            return static_cast<int>(total);
        }
        static const std::regex reNum(R"(^\d+$)");
        if (std::regex_match(e, reNum)) {
            const int value = parseIntOr(e, -1);
            if (value >= 0) return value;
        }
        return std::nullopt;
    }

    // ─── .help / .helpdoc 文档系统 ───────────────────────────
public:   // helpTopics/setHelpProvider/allHelp 供 main.cpp 注入与 api_service 聚合
    // 这条消息所在群/私聊生效的语言（AI 知识库按它检索帮助词条）。
    Locale localeOf(const Message& msg) const { return resolver_.resolve(msg); }
    // 插件好感度桥接：JS/Lua 与内置 .favor 共用 player_profiles.favor，
    // 不允许插件侧再生成一份独立存储。platform 必填，以免多适配器同 ID 串数据。
    int pluginFavorGet(const std::string& platform, const std::string& uid) const {
        if (platform.empty() || uid.empty()) return 0;
        return getFavor(platform, uid);
    }
    int pluginFavorSet(const std::string& platform, const std::string& uid, int value) {
        if (platform.empty() || uid.empty()) return 0;
        setFavorValue(platform, uid, value);
        return value;
    }
    int pluginFavorAdd(const std::string& platform, const std::string& uid, int delta) {
        if (platform.empty() || uid.empty()) return 0;
        const long long next = static_cast<long long>(getFavor(platform, uid)) + delta;
        const int value = static_cast<int>(std::clamp(next,
            static_cast<long long>((std::numeric_limits<int>::min)()),
            static_cast<long long>((std::numeric_limits<int>::max)())));
        setFavorValue(platform, uid, value);
        return value;
    }
    // first = 本次增长值（-1 表示概率判定未成长），second = 当前好感度。
    std::pair<int, int> pluginFavorGrow(const std::string& platform, const std::string& uid) {
        if (platform.empty() || uid.empty()) return {-1, 0};
        const int delta = favorGrow(platform, uid);
        return {delta, getFavor(platform, uid)};
    }

    /// Commands handled since process start (non-empty reply = a command). Read
    /// by the dashboard / .system stats. Same counter as s_cmdCount.
    static long commandCount() { return s_cmdCount.load(std::memory_order_relaxed); }

    // 插件帮助提供器（由 main.cpp 从 JsPluginManager 注入，返回 {指令名, 帮助文本}）。
    // CommandRouter 不直接依赖 JS 引擎，故用回调解耦。
    using HelpProviderFn = std::function<std::vector<std::pair<std::string, std::string>>()>;
    void setHelpProvider(HelpProviderFn f) { helpProvider_ = std::move(f); }
    using LegacyHelpRenderFn = std::function<std::string(const std::string& topic, const Message&)>;
    void setLegacyModHelpProvider(HelpProviderFn provider, LegacyHelpRenderFn render) {
        legacyModHelpProvider_ = std::move(provider); legacyModHelpRenderer_ = std::move(render);
    }
    using TemplateDirectoryFn = std::function<std::vector<std::string>(const Message&, bool)>;
    void setTemplateDirectory(TemplateDirectoryFn provider) { templateDirectory_ = std::move(provider); }
    std::string templateCommandTrigger(std::string command) const {
        for (const auto* prefix : {".", "。", "!", "！"}) {
            const std::string text(prefix);
            if (command.rfind(text, 0) == 0) { command.erase(0,text.size()); break; }
        }
        const auto prefixes = commandPrefixes();
        return (prefixes.empty() ? "." : prefixes.front()) + command;
    }

    std::optional<size_t> templateContextLength(const Message& msg, const std::string& key) const {
        if (key != "game.pls" && key != "game.gms") return std::nullopt;
        if (msg.type == MessageType::kPrivate || gGet(msg, "__name").empty()) return size_t(0);
        const auto values = gList(gGet(msg, key == "game.pls" ? "__pls" : "__gms"));
        return std::set<std::string>(values.begin(), values.end()).size();
    }

    std::string templateIdentity(const Message& msg, const std::string& parameter) const {
        const auto equals = parameter.find('=');
        const auto field = parameter.substr(0, equals);
        std::string id = equals == std::string::npos ? "" : parameter.substr(equals + 1);
        if (!id.empty() && !safe_template::identityId(id) && !(field == "gid" && id == "0")) return {};
        const auto adapter = adapters_.getAdapter(msg.adapterId);
        // Never guess another account/platform from a matching numeric ID.
        const bool currentAdapter = adapter && adapter->platform() == msg.platform;
        if (field == "gid") {
            if (id.empty()) id = msg.type == MessageType::kPrivate ? "" : msg.targetId;
            if (id.empty() || id == "0") return "私聊";
            const auto name = currentAdapter ? adapter->cachedGroupName(id) : std::string();
            return name.empty() || name == id ? "群(" + id + ")" : "[" + session_deck::memberLabel(name) + "](" + id + ")";
        }
        if (field == "self") {
            id = msg.selfId.empty() && currentAdapter ? adapter->getLoginId() : msg.selfId;
            const auto name = session_deck::memberLabel(resolveSelfName(msg));
            return id.empty() ? name : name + "(" + id + ")";
        }
        if (field == "master") {
            id.clear();
            for (const auto& master : masters()) {
                if ((!master.platform.empty() && master.platform != msg.platform)
                    || (!master.adapterId.empty() && master.adapterId != msg.adapterId)) continue;
                id = master.id; break;
            }
            if (id.empty()) return "[无主]";
        } else if (field != "uid") return {};
        if (id.empty()) id = msg.senderId;
        std::string name;
        if (id == msg.senderId) name = resolveNickDisplay(msg);
        if ((name.empty() || name == id || name == "用户") && currentAdapter)
            name = adapter->cachedUserName(id, msg.type == MessageType::kPrivate ? "" : msg.targetId);
        if (id == msg.selfId && name.empty()) name = resolveSelfName(msg);
        return name.empty() || name == id ? "用户[" + id + "]" : session_deck::memberLabel(name) + "(" + id + ")";
    }

    // Display-only access to the current message. Never expose arbitrary
    // settings, secrets, cross-user cards or writable host proxies.
    std::optional<std::string> templateContextValue(const Message& msg, const std::string& key) const {
        if (key == "uid" || key == "fromQQ" || key == "fromUser") return msg.senderId;
        if (key == "gid" || key == "fromGroup") return msg.type == MessageType::kPrivate ? "" : msg.targetId;
        if (key == "selfId") return msg.selfId;
        if (key == "nick") return displayNameRaw(msg);
        if (key == "pc") return displayNameRaw(msg);
        if (key == "user.trust") return std::to_string(senderTrust(msg));
        if (key == "user.favor") return std::to_string(getFavor(msg.platform, msg.senderId));
        if (key.rfind("print.", 0) == 0) return templateIdentity(msg, key.substr(6));
        if (key.rfind("char.", 0) == 0 && !cards_.cardLocked(msg.senderId, cardScope(msg), "r")) {
            const auto value = cards_.getAttr(msg.senderId, cardScope(msg), key.substr(5));
            if (value) return std::to_string(*value);
        }
        if (key.rfind("list_", 0) != 0) return std::nullopt;
        std::set<std::string> names;
        if (key == "list_all_deck" || key == "list_extern_deck") {
            for (const auto& name : deck_.deckNames()) {
                if (name.empty() || name.front() == '_') continue;
                const auto source = deck_.getSourceInfo(name);
                if (key == "list_extern_deck" && (!source || source->bundled)) continue;
                names.insert(name);
            }
            if (key == "list_all_deck" && msg.type != MessageType::kPrivate) {
                const auto temporary = getTempDecks(msg);
                for (const auto& [name, unused] : temporary.items())
                    if (!name.empty() && name.front() != '_') names.insert(name);
            }
        } else if (key == "list_extern_order" || key == "list_reply_deck") {
            const bool orders = key == "list_extern_order";
            if (templateDirectory_ && !isBlocked(msg) && !isGroupDisabled(msg) && !isGroupLocked(msg)
                && (orders || !isReplyDisabledFor(msg.platform, msg.type == MessageType::kPrivate ? "" : msg.targetId, msg.adapterId)))
                for (const auto& name : templateDirectory_(msg, orders)) if (!name.empty()) names.insert(name);
        } else if (key == "list_dice_sister") {
            // Ordinary users see only bots in the current group's cached member
            // list, not the installation's global account/dice inventory.
            if (msg.type != MessageType::kPrivate) if (const auto adapter = adapters_.getAdapter(msg.adapterId);
                adapter && adapter->platform() == msg.platform)
                for (const auto& id : adapter->getGroupMemberList(msg.targetId)) if (isDiceBot(id)) names.insert(id);
        } else return std::nullopt;
        std::string result;
        size_t count = 0;
        for (const auto& name : names) {
            if (++count > 200 || result.size() + name.size() > 32768) { result += "\n…"; break; }
            if (!result.empty()) result += '\n';
            result += name;
        }
        return result;
    }
    using ScopedHelpFn = std::function<std::optional<std::string>(const std::string&, const Message&)>;
    void setLegacyRuleHelp(ScopedHelpFn f) { legacyRuleHelp_ = std::move(f); }

    // 插件清单提供器（main.cpp 注入 lua/js 插件列表），供 .plugin 指令枚举/启停。
    struct PluginEntry { std::string id; std::string name; std::string kind; bool enabledGlobal = true; };
    using PluginListFn = std::function<std::vector<PluginEntry>()>;
    void setPluginProvider(PluginListFn f) { pluginProvider_ = std::move(f); }

    // 旧 Dice! `.mod` 管的是全局 Dice 模组，不是当前群的插件选择。
    struct ModEntry {
        std::string name, title, author, version, brief;
        bool enabled = true, singleFile = false, ruleCompat = false;
        int replies = 0, scripts = 0, events = 0;
    };
    using ModListFn = std::function<std::vector<ModEntry>()>;
    using ModActionFn = std::function<bool(const std::string& action, const std::string& name, std::string& error)>;
    void setModProvider(ModListFn list, ModActionFn action) {
        modProvider_ = std::move(list); modAction_ = std::move(action);
    }

    // Enabled plugin command ownership probe. It must be side-effect free: true
    // only tells the router to defer to the existing plugin fallback chain.
    using PluginCommandClaimFn = std::function<bool(const Message&, const std::string& commandBody)>;
    void setPluginCommandClaim(PluginCommandClaimFn f) { pluginCommandClaim_ = std::move(f); }

    /// True only for an audited original Dice! `.strXXX` command that maps to a
    /// real Dice!Next template.  Keeping this check exact prevents a broad
    /// `str*` reservation from blocking unrelated plugin words such as `strike`.
    bool isLegacyTextCommandName(const std::string& word) const {
        const std::string wanted = toLower(word);
        for (const auto& [legacyKey, unused] : legacyv2::msgKeyMap()) {
            (void)unused;
            if (toLower(legacyKey) == wanted) return true;
        }
        return false;
    }

    // 合并内置/自定义帮助词条、规则包、插件和文档。
    struct HelpEntry {
        std::string key, content, source; // builtin | custom | rule:<包> | plugin | file:<名> | helpdoc:<包>
        bool legacyMod = false; // Render only the selected entry, never the whole catalog.
        std::string i18nKey; // Raw templates are rendered only after selection.
        ContentFormat format = ContentFormat::kPlainText;
    };
    struct HelpEntryView {
        const std::string& key;
        const std::string& content;
        const std::string& source;
        bool legacyMod;
        const std::string& i18nKey;
        ContentFormat format;
        HelpEntry copy() const { return HelpEntry{key, content, source, legacyMod, i18nKey, format}; }
    };

    // data/help/*.md 用户自管帮助文档（第四源）。专用读写锁；启动期与 CRUD 后 loadHelpFiles。
    static std::shared_mutex& helpLock() { static std::shared_mutex m; return m; }
    static std::map<std::string, std::string>& helpFiles() { static std::map<std::string, std::string> m; return m; }
    static void loadHelpFiles() {
        std::unique_lock<std::shared_mutex> lk(helpLock());
        helpFiles().clear();
        std::error_code ec;
        if (!std::filesystem::is_directory("data/help", ec)) return;
        for (auto& e : std::filesystem::directory_iterator("data/help", ec)) {
            if (ec || !e.is_regular_file()) continue;
            std::string fn = u8str(e.path().filename());
            if (fn.size() <= 3 || fn.substr(fn.size() - 3) != ".md") continue;
            std::ifstream f(e.path(), std::ios::binary);
            std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            helpFiles()[u8str(e.path().stem())] = body;
        }
    }

    // data/helpdoc/**/*.json 结构化帮助文档（海豹 SealDice 兼容 + 随包分发的规则速查）。
    // 格式 {mod, brief, helpdoc:{词条:内容}}（值以 & 开头=别名，一级解析）。xlsx 在打包时转 json。
    struct HelpDocItem { std::string topic, content, pack, rulePack; };
    static std::shared_mutex& helpDocLock() { static std::shared_mutex m; return m; }
    static std::vector<HelpDocItem>& helpDocs() { static std::vector<HelpDocItem> v; return v; }
    // 扫描某目录下所有 *.json helpdoc，追加进 helpDocs()。packPrefix 非空时给 pack 名加前缀
    //（如规则包内的 helpdoc 标成 "<包>/<mod>"）。需在 helpDocLock 写锁下调用。
    static int scanHelpDocDir(const std::string& dir, const std::string& packPrefix = "") {
        namespace fs = std::filesystem; std::error_code ec; int added = 0;
        if (!fs::is_directory(dir, ec)) return 0;
        for (fs::recursive_directory_iterator it(dir, ec), end; it != end; it.increment(ec)) {
            if (ec) { ec.clear(); continue; }
            std::error_code fe;
            if (!it->is_regular_file(fe) || it->path().extension() != ".json") continue;
            try {
                std::ifstream f(it->path(), std::ios::binary);
                nlohmann::json j = nlohmann::json::parse(f, nullptr, false, true);
                if (!j.is_object() || !j.contains("helpdoc") || !j["helpdoc"].is_object()) continue;
                std::string pack = j.value("mod", u8str(it->path().stem()));
                if (!packPrefix.empty()) pack = packPrefix + "/" + pack;
                std::map<std::string, std::string> raw;
                for (auto e = j["helpdoc"].begin(); e != j["helpdoc"].end(); ++e)
                    if (e.value().is_string()) raw[e.key()] = e.value().get<std::string>();
                for (auto& [k, c] : raw) {
                    // Keep aliases authored and resolve only after selecting a
                    // topic, so language, source scope and later edits apply.
                    if (!k.empty() && !c.empty()) { helpDocs().push_back({k, c, pack, packPrefix}); ++added; }
                }
            } catch (...) { DICE_LOG_WARN_EXCEPTION("loading help file " + u8str(it->path())); }
        }
        return added;
    }
    static void loadHelpDocs() {
        std::unique_lock<std::shared_mutex> lk(helpDocLock());
        helpDocs().clear();
        scanHelpDocDir("data/helpdoc");
        // 各规则包自带的 helpdoc（data/rulepacks/<包>/helpdoc/）。
        namespace fs = std::filesystem; std::error_code ec;
        if (fs::is_directory("data/rulepacks", ec))
            for (auto& e : fs::directory_iterator("data/rulepacks", ec)) {
                if (ec || !e.is_directory()) continue;
                auto u = e.path().filename().u8string();
                std::string pk(u.begin(), u.end());   // UTF-8（避免非 ASCII 包名产代理字符）
                if (pk.size() > 9 && pk.substr(pk.size() - 9) == ".disabled") continue;   // 停用的包不加载 helpdoc
                scanHelpDocDir(u8str(e.path() / "helpdoc"), pk);
            }
    }

    /// 按顺序遍历当前所有可用帮助条目（去重保序：内置 → 规则包 → 插件 → 文件）。
    /// 回调拿到的是条目本身的引用，不复制正文；返回 false 即停止遍历。
    void visitHelp(Locale loc, const std::string& scope,
                   const std::function<bool(const HelpEntryView&)>& visit) const {
        bool stopped = false;
        // O(1) 去重：小写 key 哈希集（旧实现是 O(n²) 线性扫描，海量 mod helpdoc
        // 会让 .help 卡死/超时——真实查询类 mod 动辄上千词条）。
        // scope 非空 = 搜索域锁定：内置指令帮助保留，其余只收来源匹配的（在「去重前」过滤，
        // 否则别的来源的同名词条会先占位、再被过滤掉，导致域内词条反而查不到）。
        std::unordered_set<std::string> seenKeys;
        auto add = [&](const std::string& k, const std::string& c, const std::string& src, bool legacyMod = false,
                       const std::string& i18nKey = "", ContentFormat format = ContentFormat::kPlainText) {
            if (stopped || k.empty() || c.empty()) return;
            if (!scope.empty() && src != "builtin" && !helpSourceMatches(src, scope)) return;
            if (!seenKeys.insert(toLower(k)).second) return;   // 已存在
            if (!visit(HelpEntryView{k, c, src, legacyMod, i18nKey, format})) stopped = true;
        };
        for (const auto& text : i18n_.helpTemplates(loc, true))
            add(text.key.substr(11), text.value, text.builtin ? "builtin" : "custom", false, text.key, text.format);
        if (!stopped) {
            std::shared_lock<std::shared_mutex> lk(rulesLock());
            for (const auto& rp : rulePacks()) if (rp.enabled)
                for (const auto& [k, c] : rp.helpEntries) add(k, c, "rule:" + rp.name);
        }
        if (!stopped && helpProvider_)
            for (const auto& [k, c] : helpProvider_())
                if (!c.empty()) add(k, c, "plugin");
        if (!stopped && legacyModHelpProvider_)
            for (const auto& [k, c] : legacyModHelpProvider_())
                if (!c.empty()) add(k, c, "plugin", true);
        if (!stopped) {
            std::shared_lock<std::shared_mutex> lk(helpLock());
            for (const auto& [k, c] : helpFiles())
                if (!c.empty()) add(k, c, "file:" + k);
        }
        if (!stopped) {   // 结构化帮助文档（data/helpdoc，海豹兼容 + 随包速查）
            std::shared_lock<std::shared_mutex> lk(helpDocLock());
            for (const auto& h : helpDocs())
                if (!h.content.empty()) add(h.topic, h.content, "helpdoc:" + h.pack);
        }
    }

    /// 汇总当前所有可用帮助条目的副本（WebUI 列表等需要完整列表时使用）。
    std::vector<HelpEntry> allHelp(Locale loc, const std::string& scope = "") const {
        std::vector<HelpEntry> v;
        visitHelp(loc, scope, [&](const HelpEntryView& e) { v.push_back(e.copy()); return true; });
        return v;
    }

    /// 只取条目名（列表、模糊查找、导入核对用），不复制正文。
    std::vector<std::string> helpKeys(Locale loc, const std::string& scope = "") const {
        std::vector<std::string> keys;
        visitHelp(loc, scope, [&](const HelpEntryView& e) { keys.push_back(e.key); return true; });
        return keys;
    }

    /// 按名称（不分大小写）查一个条目，命中即停。
    std::optional<HelpEntry> findHelp(Locale loc, const std::string& lowerTopic, const std::string& scope = "") const {
        std::optional<HelpEntry> found;
        visitHelp(loc, scope, [&](const HelpEntryView& e) {
            if (toLower(e.key) != lowerTopic) return true;
            found = e.copy();
            return false;
        });
        return found;
    }

    // 溯洄/OneDice 引用：查一个帮助词条的原始内容（供 {克苏鲁} 这类交叉引用 + 牌堆回调）。
    std::optional<std::string> helpEntryContent(const std::string& name) const {
        std::string n = toLower(trim(name));
        if (n.empty()) return std::nullopt;
        std::shared_lock<std::shared_mutex> lk(helpDocLock());
        std::unordered_set<std::string> seen;
        for (int depth = 0; depth < 16 && seen.insert(n).second; ++depth) {
            const HelpDocItem* found = nullptr;
            for (const auto& h : helpDocs())
                if (!h.content.empty() && toLower(h.topic) == n) { found = &h; break; }
            if (!found) return std::nullopt;
            if (found->content.front() != '&') return found->content;
            n = toLower(trim(found->content.substr(1)));
        }
        return std::nullopt;
    }
    // 「像骰子/算式」：含数字且仅由 0-9 dD +-*/() 空格 kKhHlLxX 组成。
    static bool looksDiceExpr(const std::string& s) {
        if (s.empty()) return false;
        bool hasDigit = false;
        for (unsigned char c : s) {
            if (std::isdigit(c)) { hasDigit = true; continue; }
            if (c=='d'||c=='D'||c=='+'||c=='-'||c=='*'||c=='/'||c=='('||c==')'||c==' '||
                c=='k'||c=='K'||c=='h'||c=='H'||c=='l'||c=='L'||c=='x'||c=='X') continue;
            return false;
        }
        return hasDigit;
    }
    // 只展开 {引用}：帮助词条(递归) / {%_1D3} 内联骰子。不碰 [..]。
    std::string expandBracesOnly(std::string s, const Message& msg, int depth) const {
        if (depth > 8) return s;
        size_t pos = 0;
        while (true) {
            size_t lq = s.find('{', pos); if (lq == std::string::npos) break;
            size_t rq = s.find('}', lq); if (rq == std::string::npos) break;
            std::string name = s.substr(lq + 1, rq - lq - 1);
            std::string res; bool handled = false;
            if (auto h = helpEntryContent(name)) { res = expandHelpRefs(*h, msg, depth + 1); handled = true; }
            if (!handled) {
                std::string dx = name;
                while (!dx.empty() && (dx.front() == '%' || dx.front() == '_')) dx.erase(dx.begin());
                if (looksDiceExpr(dx)) { auto r = engine_.roll(dx); if (r.ok()) { res = std::to_string(r.modifiedTotal); handled = true; } }
            }
            if (handled) { s.replace(lq, rq - lq + 1, res); pos = lq + res.size(); }
            else pos = rq + 1;
        }
        return s;
    }
    // 展开帮助/牌堆词条里的溯洄引用与计算（#帮助文档和牌堆支持溯洄格式函数）：
    //   {克苏鲁} → 展开该词条内容；[{%_1D3}*{%_1D20}] → 含 {的方括号块当算式求值；
    //   纯 [例子]（不含 {）保持原样，避免把帮助里的示例表达式误算。
    std::string expandHelpRefs(std::string s, const Message& msg, int depth = 0) const {
        if (depth > 8) return s;
        if (s.find('{') == std::string::npos && s.find('[') == std::string::npos) return s;
        size_t pos = 0;
        while (true) {
            size_t lb = s.find('[', pos); if (lb == std::string::npos) break;
            size_t rb = s.find(']', lb); if (rb == std::string::npos) break;
            std::string inner = s.substr(lb + 1, rb - lb - 1);
            if (inner.find('{') != std::string::npos) {        // 计算块：先展开内部引用/骰子再整体求值
                std::string e = expandBracesOnly(inner, msg, depth + 1);
                auto r = engine_.roll(e);
                std::string val = r.ok() ? std::to_string(r.modifiedTotal) : ("[" + inner + "]");
                s.replace(lb, rb - lb + 1, val); pos = lb + val.size();
            } else pos = rb + 1;
        }
        return expandBracesOnly(s, msg, depth);
    }

    // 可视化生成器「实时测试」结果：matched=是否命中规则指令层；reply=渲染输出；
    // status: ""=正常 / "render_fail"=表达式引用缺失属性或未知函数 / "disabled"=被该规则屏蔽。
    struct RuleTestResult { bool matched = false; std::string reply; std::string status; };

    /// 对一段「未保存」的规则包 JSON 求值一条指令，不落库、不依赖群激活。仅覆盖规则
    /// 指令层（别名重写 → 自定义指令 DSL → 屏蔽），供可视化生成器边编辑边试。
    /// mockAttrs 提供测试属性值（{力量} 等公式），nick 用作 {nick}。
    RuleTestResult testRulePackCommand(const std::string& packJson, const std::string& command,
                                       const std::map<std::string, int>& mockAttrsRaw,
                                       const std::string& nick) {
        RuleTestResult res;
        nlohmann::json j;
        try { j = nlohmann::json::parse(packJson); }
        catch (const std::exception& e) { res.status = std::string("json:") + e.what(); return res; }

        std::map<std::string, std::string> add, alias;
        std::vector<std::string> disable;
        if (j.contains("commands") && j["commands"].is_object()) {
            const auto& c = j["commands"];
            if (c.contains("add") && c["add"].is_object())
                for (auto& [k, v] : c["add"].items()) {
                    if (v.is_string()) add[k] = v.get<std::string>();
                    else if (v.is_object() && v.contains("output") && v["output"].is_string())
                        add[k] = v["output"].get<std::string>();
                }
            if (c.contains("alias") && c["alias"].is_object())
                for (auto& [k, v] : c["alias"].items()) if (v.is_string()) alias[k] = v.get<std::string>();
            if (c.contains("disable") && c["disable"].is_array())
                for (auto& d : c["disable"]) if (d.is_string()) disable.push_back(d.get<std::string>());
        }

        std::map<std::string, int> mock;   // 规范化属性名（primary() 按 canonical 查找）
        for (auto& [k, v] : mockAttrsRaw) mock[CharacterCardStore::canonical(k)] = v;

        Message msg;
        msg.platform = "onebot_v11";
        msg.type = MessageType::kGroup;
        msg.senderId = "__ruletest__";
        msg.senderName = nick.empty() ? std::string("\xe6\xb5\x8b\xe8\xaf\x95") : nick;  // 测试
        msg.targetId = "__ruletestgrp__";

        std::string cmd = stripPrefix(trim(command));
        if (cmd.empty()) return res;

        // 1) 别名重写（同 handleMessage 顶部逻辑）。
        if (!alias.empty()) {
            auto [w, rest] = splitCommand(cmd);
            auto it = alias.find(w);
            if (it != alias.end()) cmd = it->second + (rest.empty() ? "" : " " + rest);
            else for (auto& [k, tgt] : alias)
                if (!k.empty() && cmd.rfind(k, 0) == 0) { cmd = tgt + cmd.substr(k.size()); break; }
        }
        // 2) 自定义指令（首词精确，其次忽略大小写）。
        if (!add.empty()) {
            auto [w, rest] = splitCommand(cmd);
            const std::string* tmpl = nullptr;
            if (auto it = add.find(w); it != add.end()) tmpl = &it->second;
            else { std::string wl = toLower(w); for (auto& [k, v] : add) if (toLower(k) == wl) { tmpl = &v; break; } }
            if (tmpl) {
                res.matched = true;
                if (auto out = renderCustomCmd(*tmpl, msg, rest, &mock)) res.reply = *out;
                else res.status = "render_fail";
                return res;
            }
        }
        // 3) 屏蔽（命中即静默）。
        if (!disable.empty()) {
            std::string w = toLower(splitCommand(cmd).first), cl = toLower(cmd);
            for (auto& d : disable)
                if (w == d || cl.rfind(d, 0) == 0) { res.matched = true; res.status = "disabled"; return res; }
        }
        return res;   // matched=false：规则层未命中（会落到内置/其他处理）
    }

private:
    std::optional<HelpEntry> selectHelpExact(const std::string& topic, const Message& msg, Locale loc) const {
        const auto scope = getGroupSetting(msg, "helpScope");
        if (auto rp = activeRulePack(msg); rp && (scope.empty() || helpSourceMatches("rule:" + rp->name, scope)))
            for (const auto& [k, c] : rp->helpEntries) if (toLower(k) == topic && !c.empty())
                return HelpEntry{k, c, "rule:" + rp->name};
        if (scope.empty() && legacyRuleHelp_) if (auto text = legacyRuleHelp_(topic, msg))
            return HelpEntry{topic, *text, "plugin"};
        const auto preferred = helpdocDefaultSource(msg);
        if (!preferred.empty()) {
            std::shared_lock<std::shared_mutex> lock(helpDocLock());
            for (const auto& h : helpDocs())
                if (!h.content.empty() && toLower(h.topic) == topic && helpSourceMatches(h.pack, preferred)
                    && (scope.empty() || helpSourceMatches("helpdoc:" + h.pack, scope)))
                    return HelpEntry{h.topic, h.content, "helpdoc:" + h.pack};
        }
        return findHelp(loc, topic, scope);
    }

    std::string renderSelectedHelp(HelpEntry entry, const Message& msg, Locale loc) const {
        I18n::TemplateContextScope templateScope(
            [&](const std::string& key) { return templateContextValue(msg, key); },
            [&](const std::string& key) { return templateContextLength(msg, key); });
        std::unordered_set<std::string> seen;
        for (int depth = 0; depth < 16; ++depth) {
            const auto topic = toLower(trim(entry.key));
            if (!seen.insert(topic).second) break;
            // Detect only the authored alias. Interpolated user text must never
            // become a new redirect or change which source is permitted.
            if (entry.content.empty() || entry.content.front() != '&') {
                if (entry.legacyMod && legacyModHelpRenderer_) return legacyModHelpRenderer_(entry.key, msg);
                // Expand only authored legacy references before substituting
                // message data; a nickname containing {1d6} is not a roll.
                return i18n_.previewWithReferences(loc, expandHelpRefs(entry.content, msg), {}, entry.format);
            }
            const auto target = toLower(trim(stripPrefix(trim(entry.content.substr(1)))));
            auto next = selectHelpExact(target, msg, loc);
            if (!next) return i18n_.tr(loc, "help.unknown", {{"topic", target}});
            entry = std::move(*next);
        }
        DICE_LOG_WARN("帮助别名存在循环或超过 16 层：{}", entry.key);
        return i18n_.tr(loc, "help.unknown", {{"topic", entry.key}});
    }
    std::string handleHelp(Locale loc, const std::string& args, const Message& msg) {
        const std::string toggle = toLower(trim(args));
        if (toggle == "on" || toggle == "off") {
            if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "group.private");
            if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
            const bool enabled = toggle == "on";
            setGroupCmdDisabled(msg, "help", !enabled);
            return i18n_.tr(loc, enabled ? "gate.cmd_on" : "gate.cmd_off", {{"cmd", "help"}});
        }
        std::string topic = toLower(trim(args));
        if (topic.empty()) return i18n_.tr(loc, "help.main");
        topic = toLower(trim(stripPrefix(topic)));   // 容忍 ".help .r"
        if (auto entry = selectHelpExact(topic, msg, loc)) return renderSelectedHelp(*entry, msg, loc);
        if (auto text = fallbackHelp(loc, msg, topic)) return *text;
        // C#（搜索域）：本群锁定了搜索范围 → 在「构建时」就只收该来源(+内置)，过滤掉其它内容。
        std::string scope = getGroupSetting(msg, "helpScope");
        if (!scope.empty()) {
            bool hasDoc = false;
            visitHelp(loc, scope, [&](const HelpEntryView& e) { hasDoc = e.source != "builtin"; return !hasDoc; });
            if (!hasDoc) return i18n_.tr(loc, "helpdoc.scope.empty", {{"scope", scope}, {"topic", topic}});
        }
        // 模糊查找：唯一命中→显示；多个→列候选；无→未知。（精确命中已在 selectHelpExact 处理）
        const auto keys = helpKeys(loc, scope);
        auto hits = fuzzyFind(topic, keys);
        if (hits.size() == 1)
            if (auto entry = selectHelpExact(toLower(hits[0]), msg, loc)) return renderSelectedHelp(*entry, msg, loc);
        const bool similar = hits.empty();
        if (similar) {
            // Only .help gets the looser fallback. Never guess a deck, a
            // template reference or an alias target. Recheck source priority.
            const auto matches = help_similarity::suggest(topic, keys);
            if (matches.empty()) {   // 没有相近的名称，改为查找正文
                if (auto found = searchHelpText(loc, topic, msg, true)) return *found;
                return i18n_.tr(loc, "help.unknown", {{"topic", topic}});
            }
            if (matches.size() == 1 && matches.front().score >= help_similarity::autoRedirect) {
                const auto& key = matches.front().key;
                if (auto entry = selectHelpExact(toLower(key), msg, loc)) {
                    const auto header = i18n_.tr(loc, "help.redirect", {{"topic", topic}, {"match", key}});
                    return header + "\n" + renderSelectedHelp(*entry, msg, loc);
                }
            }
            for (const auto& match : matches) hits.push_back(match.key);
        } else {
            // Within the prefix / substring tier prefer the shortest completion.
            const auto n = (std::min)(hits.size(), help_similarity::limit);
            std::partial_sort(hits.begin(), hits.begin() + n, hits.end(), [](const auto& a, const auto& b) {
                return a.size() == b.size() ? a < b : a.size() < b.size();
            });
            hits.resize(n);
        }
        const auto prefixes = commandPrefixes();
        const auto prefix = prefixes.empty() ? "." : prefixes.front();
        qq_rich::Card card;
        std::string list;
        for (const auto& hit : hits) {
            const auto command = prefix + "help " + hit;
            if (!list.empty()) list += "\n";
            list += command;
            const auto normalized = toLower(trim(hit));
            if (normalized == "on" || normalized == "off") continue;
            if (qq_rich::Command action{hit, command}; qq_rich::validCommand(action))
                card.commands.push_back(std::move(action));
        }
        auto reply = i18n_.tr(loc, similar ? "help.suggestions" : "help.ambiguous", {{"topic", topic}, {"list", list}});
        if (msg.platform == "qq_official" && msg.type != MessageType::kChannel && !card.commands.empty()) {
            card.original = reply;
            card.title = prefix + "help";
            officialCard_ = std::make_shared<const qq_rich::Card>(std::move(card));
        }
        return reply;
    }

    // 当前生效的默认帮助来源（本群优先，回退全局配置）。空=未设。
    std::string helpdocDefaultSource(const Message& msg) const {
        std::string g = getGroupSetting(msg, "helpDefault");
        if (!g.empty()) return g;
        return cfg_.get<std::string>("dice/helpdoc_default", std::string());
    }
    // helpdoc 条目的来源(pack)是否匹配用户给的来源名：整体相等 / 末段相等 / 子串包含（不分大小写）。
    static bool helpSourceMatches(const std::string& pack, const std::string& src) {
        std::string p = toLower(pack), s = toLower(src);
        if (s.empty()) return false;
        if (p == s) return true;
        if (auto sl = p.rfind('/'); sl != std::string::npos && p.substr(sl + 1) == s) return true;
        return p.find(s) != std::string::npos;
    }
    // .helpdoc default [来源名 | clear]：设/查/清本群默认帮助来源。
    std::string handleHelpDefault(Locale loc, const std::string& arg, const Message& msg) {
        std::string a = trim(arg);
        if (a.empty()) {   // 查看当前 + 列出可选来源
            std::string cur = helpdocDefaultSource(msg);
            std::set<std::string> srcs;
            { std::shared_lock<std::shared_mutex> lk(helpDocLock());
              for (const auto& h : helpDocs()) if (!h.pack.empty()) srcs.insert(h.pack); }
            std::string list; for (const auto& s : srcs) { if (!list.empty()) list += " "; list += s; }
            return i18n_.tr(loc, "helpdoc.default.show",
                {{"cur", cur.empty() ? i18n_.tr(loc, "helpdoc.default.none") : cur}, {"list", list}});
        }
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        std::string la = toLower(a);
        if (la == "clear" || la == "off" || la == "none" || la == "clr") {
            setGroupSetting(msg, "helpDefault", "");
            return i18n_.tr(loc, "helpdoc.default.cleared");
        }
        setGroupSetting(msg, "helpDefault", a);
        return i18n_.tr(loc, "helpdoc.default.set", {{"src", a}});
    }

    // 搜索域（每群独立）：.helpdoc scope [来源名 | clear]
    //   设定后，本群 .help 查询只在该来源内进行（内置指令帮助仍保留），直到清除或改设。
    std::string handleHelpScope(Locale loc, const std::string& arg, const Message& msg) {
        std::string a = trim(arg);
        if (a.empty()) {   // 查看当前 + 列出可选来源
            std::string cur = getGroupSetting(msg, "helpScope");
            std::set<std::string> srcs;
            { std::shared_lock<std::shared_mutex> lk(helpDocLock());
              for (const auto& h : helpDocs()) if (!h.pack.empty()) srcs.insert(h.pack); }
            std::string list; for (const auto& s : srcs) { if (!list.empty()) list += " "; list += s; }
            return i18n_.tr(loc, "helpdoc.scope.show",
                {{"cur", cur.empty() ? i18n_.tr(loc, "helpdoc.scope.none") : cur}, {"list", list}});
        }
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "helpdoc.scope.group_only");
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        std::string la = toLower(a);
        if (la == "clear" || la == "off" || la == "none" || la == "clr" ||
            la == "\xe8\xa7\xa3\xe9\x99\xa4" || la == "\xe5\x85\xa8\xe9\x83\xa8") {   // 解除 / 全部
            setGroupSetting(msg, "helpScope", "");
            return i18n_.tr(loc, "helpdoc.scope.cleared");
        }
        setGroupSetting(msg, "helpScope", a);
        return i18n_.tr(loc, "helpdoc.scope.set", {{"src", a}});
    }

    std::string handleHelpDoc(Locale loc, const std::string& args, const Message& msg) {
        // .helpdoc default [来源] —— 切换默认帮助来源优先级（dnd3r/dnd5r 同名词条择优）。
        // 搜索域：.helpdoc scope [来源|clear] —— 把本群帮助搜索「锁定」到某来源，只查它（更强）。
        {
            auto [sub, rest] = splitCommand(trim(args));
            std::string sl = toLower(trim(sub));
            if (sl == "default") return handleHelpDefault(loc, trim(rest), msg);
            if (sl == "scope" || sl == "\xe6\x90\x9c\xe7\xb4\xa2\xe5\x9f\x9f" || sl == "\xe5\x9f\x9f")  // 搜索域 / 域
                return handleHelpScope(loc, trim(rest), msg);
        }
        std::string topic = toLower(trim(args));
        if (auto edited = editHelpEntry(loc, msg, trim(args))) return *edited;
        if (!topic.empty()) return handleHelp(loc, args, msg);   // .helpdoc <topic> == .help <topic>
        // 默认文案只给「怎么用」提示，不再罗列全部条目（海量 mod helpdoc 会刷屏）。
        // 仅当骰主把模板改回含 {list} 时，才构建完整条目列表（保留 {list} 变量）。
        if (i18n_.tr(loc, "helpdoc.list", {}).find("{list}") == std::string::npos)
            return i18n_.tr(loc, "helpdoc.list", {});
        std::string list;
        for (const auto& key : helpKeys(loc)) { if (!list.empty()) list += " "; list += "." + key; }
        return i18n_.tr(loc, "helpdoc.list", {{"list", list}});
    }

    bool senderIsGroupInviter(const Message& msg) const {
        if ((msg.type != MessageType::kGroup && msg.type != MessageType::kChannel) || msg.adapterId.empty()
            || msg.targetId.empty()) return false;
        if (msg.platform != "qq_official")
            return groupSettingValue(msg.platform, msg.targetId, "inviter", msg.adapterId)
                == msg.senderId;
        if (!msg.extra.is_object()) return false;
        const auto native = msg.extra.value("__identity_native_sender", std::string());
        auto* st = db_.getStorage();
        if (!st || native.empty()) return false;
        try {
            // GROUP_ADD_ROBOT stores op_member_openid for this specific bot/group.
            // The normalized public sender ID is not the invitation identity.
            namespace orm = sqlite_orm;
            const auto rows = st->get_all<GroupAccountSettingRow>(orm::where(
                orm::c(&GroupAccountSettingRow::adapterId) == msg.adapterId
                and orm::c(&GroupAccountSettingRow::platform) == msg.platform
                and orm::c(&GroupAccountSettingRow::groupId) == msg.targetId
                and orm::c(&GroupAccountSettingRow::key) == std::string("inviter")));
            return !rows.empty() && rows.front().value == native;
        } catch (...) { return false; }
    }

    /// .bot / .bot on / .bot off, with account targeting for multi-bot groups:
    ///   .bot5080  /  .bot on 5080  → only the bot whose id ends with 5080 responds.
    std::optional<std::string> tryHandleBot(Locale loc, const Message& msg,
                                            const std::string& cmd) {
        const auto parsed = parseBotControlCommand(cmd);
        if (!parsed) return std::nullopt;
        const std::string& target = parsed->target;
        const std::string& action = parsed->action;

        // Account targeting: a target id was given but it isn't this bot → stay silent.
        if (!target.empty() && !idMatchesSelf(target, msg.selfId)) {
            return std::string();
        }

        if (parsed->feature == "text") {
            if (action == "plain" || action == "rich") {
                const bool allowed = msg.type == MessageType::kPrivate || msg.fromSelf || isMaster(msg)
                    || senderIsGroupAdmin(msg);
                if (!allowed) return i18n_.tr(loc, "gate.no_perm");
                setGroupSetting(msg, conversationTextKey(msg), action == "plain" ? "1" : "");
            }
            return i18n_.tr(loc, "bot.text_usage", {{"state", i18n_.tr(loc,
                conversationPlainText(msg) ? "bot.text_plain" : "bot.text_follow")}});
        }
        // .bot on/off 需群管权限（原版 DiceEvent.cpp:3216 canRoomHost 门控 on/off）。
        if (!action.empty() && !senderIsGroupAdmin(msg))
            return i18n_.tr(loc, "gate.no_perm");
        if (!parsed->feature.empty()) {
            if (msg.type == MessageType::kPrivate || msg.targetId.empty())
                return i18n_.tr(loc, "bot.feature_group_only");
            const auto& feature = parsed->feature;
            const auto name = i18n_.tr(loc, "bot.feature_" + feature);
            const bool enabled = groupFeatureEnabled(msg, feature);
            if (action.empty())
                return i18n_.tr(loc, enabled ? "bot.feature_state_on" : "bot.feature_state_off", {{"feature", name}});
            const bool requested = action == "on";
            if (enabled == requested)
                return i18n_.tr(loc, enabled ? "bot.feature_already_on" : "bot.feature_already_off", {{"feature", name}});
            const auto warning = updateGroupControl(loc, msg, feature, requested);
            notifyMasters({"group_control", "群功能开关变更", "已" + std::string(requested ? "启用" : "停用") +
                dice::notice::groupIdentity(groupSettingValue(msg.platform, msg.targetId, "name", msg.adapterId), msg.targetId) + "的「" + name + "」功能。", 2}, msg.adapterId);
            return i18n_.tr(loc, requested ? "bot.feature_on" : "bot.feature_off", {{"feature", name}})
                + (warning.empty() ? "" : "\n" + warning);
        }
        // Repeated on/off: tell the user it's already in that state (customizable).
        const bool currentlyOff = (getGroupSetting(msg, "enabled") == "0");
        if (action == "on") {
            if (!currentlyOff) return i18n_.tr(loc, "bot.already_on");
            updateGroupControl(loc, msg, "", true);
            notifyMasters({"group_control", "群指令开关变更", "已启用" + dice::notice::groupIdentity(
                groupSettingValue(msg.platform, msg.targetId, "name", msg.adapterId), msg.targetId) + "的普通指令响应。", 2}, msg.adapterId);
            return i18n_.tr(loc, "bot.on");
        }
        if (action == "off") {
            if (currentlyOff) return i18n_.tr(loc, "bot.already_off");
            const auto warning = updateGroupControl(loc, msg, "", false);
            notifyMasters({"group_control", "群指令开关变更", "已停用" + dice::notice::groupIdentity(
                groupSettingValue(msg.platform, msg.targetId, "name", msg.adapterId), msg.targetId) + "的普通指令响应。", 2}, msg.adapterId);
            return i18n_.tr(loc, "bot.off") + (warning.empty() ? "" : "\n" + warning);
        }
        // 三行系统信息固定置顶；原版 strBotHeader / strBotMsg 仅作为附加说明。
        // {self} 等占位符由 main.cpp 的 applySelf 统一在最终回复里替换。
        std::string out = botBanner(msg.platform, cfg_.get<std::string>("i18n/default_locale", "zh-Hans"), expressionOrder(msg));
        const auto settings = diceSettingsFor(msg);
        const std::string header = settings.value("bot_header", std::string());
        const std::string footer = settings.value("bot_msg", std::string(kDefaultBotMessage));
        if (!header.empty()) out += "\n" + i18n_.previewWithReferences(loc, header, {});
        if (!footer.empty()) out += "\n" + i18n_.previewWithReferences(loc, footer, {});
        return out;
    }

    static bool isAllDigits(const std::string& s) {
        if (s.empty()) return false;
        for (char c : s) if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        return true;
    }

    /// A target id matches this bot if it equals the full self-id or its suffix
    /// (so the last 4 digits of the account work as a shorthand).
    static bool idMatchesSelf(const std::string& target, const std::string& selfId) {
        if (selfId.empty() || target.empty()) return false;
        if (target == selfId) return true;
        return target.size() < selfId.size() &&
               selfId.compare(selfId.size() - target.size(), target.size(), target) == 0;
    }

public:
    static std::string conversationTextKey(const Message& msg) {
        return msg.type == MessageType::kPrivate ? "replyTextPrivate" : "replyTextGroup";
    }
    bool conversationPlainText(const Message& msg) const {
        return getGroupSetting(msg, conversationTextKey(msg)) == "1";
    }
    bool isTextControl(const Message& msg) const {
        auto body = commandBody(msg.content);
        if (!body) body = forcedSafetyCommandBody(msg.content);
        const auto control = body ? parseBotControlCommand(*body) : std::nullopt;
        return control && control->feature == "text";
    }
    // These are stored preferences. The existing bot-off/@ and hard-lock gates
    // are applied separately by each execution path; a sub-switch never wakes a bot.
    static std::string groupFeatureKey(const std::string& feature) {
        if (feature == "log") return "logEnabled";
        if (feature == "reply") return "replyDisabled";
        if (feature == "roll") return "rollEnabled";
        if (feature == "plugin") return "pluginEnabled";
        return "";
    }
    bool groupFeatureEnabled(const Message& msg, const std::string& feature) const {
        if (msg.type == MessageType::kPrivate || msg.targetId.empty()) return true;
        const auto key = groupFeatureKey(feature);
        if (key.empty()) return false;
        const auto value = getGroupSetting(msg, key);
        return feature == "reply" ? value != "1" : value != "0";
    }
    bool isLogRecording(const Message& msg) const {
        if (msg.type == MessageType::kPrivate || msg.targetId.empty()
            || isGroupDisabled(msg) || !groupFeatureEnabled(msg, "log")) return false;
        const int id = activeLogId(msg);
        auto* st = db_.getLogStorage();
        if (id <= 0 || !st) return false;
        try { return st->get<GameLogRow>(id).status == 0; } catch (...) { return false; }
    }
    // Shared by chat and WebUI. Keep the active session and its user's pause
    // state intact, but stop the timer while either controlling switch is off.
    std::string updateGroupControl(Locale loc, const Message& msg, const std::string& feature, bool enabled) {
        if (msg.type == MessageType::kPrivate || msg.targetId.empty()) return "";
        const auto key = feature.empty() ? "enabled" : groupFeatureKey(feature);
        if (key.empty()) return "";
        const bool recording = isLogRecording(msg);
        setGroupSetting(msg, key, (feature == "reply" ? !enabled : enabled) ? "1" : "0");
        const bool nowRecording = isLogRecording(msg);
        if (recording && !nowRecording) {
            const int id = activeLogId(msg);
            timerStop(msg, id);
            auto name = getGroupSetting(msg, "activeLogName");
            if (name.empty()) name = "log" + std::to_string(id);
            return i18n_.tr(loc, "bot.log_paused_notice", {{"name", name}});
        }
        if (!recording && nowRecording && timerEnabled(msg)) timerStart(msg, activeLogId(msg));
        return "";
    }

    std::string rollExpressionForAi(const Message& msg, const std::string& expression) {
        if (!groupFeatureEnabled(msg, "roll")) return "";
        auto result = evaluateExpression(msg, expression);
        return result.ok ? result.detail
                         : (std::string("表达式无效: ") + result.error);
    }

    /// Whether this message explicitly @s this bot (not @all).
    static bool isAtSelf(const Message& msg) {
        return !msg.selfId.empty()
            && std::find(msg.atList.begin(), msg.atList.end(), msg.selfId) != msg.atList.end();
    }

    /// 骰娘回复里对发送者的称呼（不带包裹符号）。
    std::string replyNameOf(const Message& msg) const { return displayNameRaw(msg); }

    std::string pluginMentionName(const Message& msg, const std::string& uid) const {
        if (uid.empty() || uid == "all" || uid == msg.selfId) return {};
        return personNameOf(msg, uid);
    }

    /// `.group ban/kick @成员` 要先知道对方是不是群主或管理员。
    bool unknownModerationTarget(const Message& msg, const std::string& word, const std::string& cmd, const std::string& uid) const {
        if (word != "group") return false;
        const auto sub = splitCommand(trim(splitCommand(toLower(cmd)).second)).first;
        const auto a = adapters_.getAdapter(msg.adapterId);
        return a && (sub == "ban" || sub == "kick") && !a->knowsMemberRole(msg.targetId, uid);
    }

    // 只在真实群聊里为需要显示玩家称呼的指令预查单个未知成员。
    std::string unresolvedMentionTarget(const Message& msg) const {
        if (msg.atList.empty() || msg.type != MessageType::kGroup ||
            (msg.platform != "onebot_v11" && msg.platform != "milky")) return {};
        const auto cmd = commandBody(msg.content);
        if (!cmd || !consumesAtTarget(msg.content)) return {};
        const auto word = splitCommand(toLower(*cmd)).first;
        if (word == "admin" && !isMaster(msg)) return {};
        if ((word == "trust" || word == "user") && trustCommandLevel(msg) < kTrustAdmin) return {};
        if (word != "admin" && word != "trust" && word != "user" && !word.starts_with("pc")
            && word != "group" && !isFavorCmd(word) && !groupFeatureEnabled(msg, "roll")) return {};
        const auto uid = atTarget(msg);
        if (!positiveQQId(uid) || !positiveQQId(msg.targetId) || uid == msg.senderId ||
            mentionsOtherKnownDiceBot(msg) || isBlocked(msg) || isGroupDisabled(msg) ||
            (!knownMemberName(msg, uid).empty() && !unknownModerationTarget(msg, word, *cmd, uid))) return {};
        const bool characterOnly = word.starts_with("r") || word.starts_with("h") || word.starts_with("ba")
            || word.starts_with("sc") || word.starts_with("ww") || word.starts_with("dx") || word.starts_with("en");
        if (characterOnly && !rollCardName(uid, cards_.boundCard(uid, cardScope(msg))).empty()) return {};
        return uid;
    }

    /// 群消息没有带来可信的发送者身份，而这条消息的处理又要看身份时返回 true：先向平台
    /// 查明再处理，免得管理员被当成普通成员拒绝。掷骰、人物卡等日常指令不看身份，不查。
    bool needsSenderRole(const Message& msg) const {
        if (msg.type != MessageType::kGroup || msg.fromSelf ||
            !positiveQQId(msg.targetId) || !positiveQQId(msg.senderId)) return false;
        try { if (!msg.extra.value("role", std::string()).empty()) return false; } catch (...) {}
        if (!commandMayNeedRole(msg.content) && groupAutoModerationAction(msg).empty()) return false;
        if (isMaster(msg) || isBlocked(msg) || mentionsOtherKnownDiceBot(msg) || isForAnotherBot(msg)) return false;
        const auto adapter = adapters_.getAdapter(msg.adapterId);
        return adapter && adapter->canQueryMemberRole(msg.targetId, msg.senderId);
    }

    /// 只列出确定不看群身份的常用指令；其余（含插件指令）一律当作可能要看。
    bool commandMayNeedRole(const std::string& content) const {
        const auto body = commandBody(content);
        if (!body) return false;
        const auto cmd = toLower(trim(*body));
        if (cmd.empty() || std::ispunct(static_cast<unsigned char>(cmd[0]))) return false;   // 「……」之类
        const auto [word, rest] = splitCommand(cmd);
        for (const char* mode : {"rpmode", "coc7r", "c7r"}) if (word.starts_with(mode)) return true;
        if (word == "me" || word == "jrrp") {
            const auto sub = splitCommand(rest).first;
            return sub == "on" || sub == "off";
        }
        if (word.starts_with("team")) {   // 移出、更名、删除与全队录卡要看身份
            for (const char* action : {"rm", "del", "clear", "rename", "st"})
                if (trim(cmd.substr(4)).starts_with(action)) return true;
            return false;
        }
        if (word != "group" && consumesAtTarget(content)) return false;
        for (const std::string_view daily : {"st", "nn", "nnn", "name", "draw", "ti", "li", "coc", "dnd"})
            if (word.starts_with(daily) && (word.size() == daily.size()
                || !std::isalpha(static_cast<unsigned char>(word[daily.size()])))) return false;
        return !(word == "help" && rest.empty());
    }

    /// Anti-chaos gate for multi-bot groups: returns true if the message @s
    /// another bot but NOT this one (then this bot should stay silent).
    /// Mirrors the original DiceFilter's `isOtherCalled && !isCalled`.
    bool isForAnotherBot(const Message& msg) const {
        if (msg.atList.empty()) return false;
        bool atSelf = false, atAll = false, atOther = false;
        for (const auto& id : msg.atList) {
            if (id == "all") atAll = true;
            else if (!msg.selfId.empty() && id == msg.selfId) atSelf = true;
            else atOther = true;
        }
        if (!(atOther && !atSelf && !atAll)) return false;
        // Commands that take an @target as an argument (e.g. ".pc @某人" to view
        // someone's card) legitimately @ a player, not another bot — let them run.
        if (consumesAtTarget(msg.content)) return false;
        return true;
    }

    // ─── 骰娘探测 ───────────────────────────────────────
    /// 是否已识别为骰娘（banlist listType=2）。
    bool isDiceBot(const std::string& userId) const { return banlistHas(0, 2, userId); }

    /// Whether this message explicitly targets a *known* other dice bot.
    /// This is intentionally stricter than isForAnotherBot(): roll/card commands
    /// may @ a player as an argument, but an account already recorded in the dice
    /// bot list must never be treated as that player.  The check happens before
    /// command/plugin dispatch so self-control cannot accidentally execute a
    /// command meant for another dice bot.
    bool mentionsOtherKnownDiceBot(const Message& msg) const {
        if (msg.atList.empty()) return false;
        bool atSelf = false, atAll = false;
        for (const auto& id : msg.atList) {
            if (id == "all") atAll = true;
            else if (!msg.selfId.empty() && id == msg.selfId) atSelf = true;
        }
        // When this bot is explicitly included (or @all is used), retain normal
        // multi-target semantics: this bot was addressed too.
        if (atSelf || atAll) return false;
        for (const auto& id : msg.atList)
            if (id != "all" && id != msg.selfId && isDiceBot(id)) return true;
        return false;
    }

    // 每群最近一次 .bot 探测的时间戳（epoch 秒）。只有骰子横幅在探测后很短时间
    // 内出现，才判定发送者是骰娘——防止有人复制粘贴 .bot 回执被误识别为骰娘。
    mutable std::mutex botProbeMu_;
    std::map<std::string, long> lastBotProbe_;
    /// 骰娘识别时间窗（秒）：横幅须在最近一次 .bot 探测后这么多秒内出现。
    long diceBotProbeWindow() const { return cfg_.get<int>("dice/dicebot_probe_window_sec", 2); }

    /// 记录一次群内 .bot 探测（供 detectDiceBot 的时间窗判定）。
    void recordBotProbe(const Message& msg) {
        if (msg.type != MessageType::kGroup || msg.targetId.empty()) return;
        // `.bot` and `。bot` deliberately remain valid probes even when the
        // corresponding familiar prefix has been removed from configuration.
        auto body = commandBody(msg.content);
        if (!body) return;
        std::string low = toLower(*body);
        if (low.rfind("bot", 0) != 0) return;              // 不是 .bot 家族
        if (low.size() > 3 && low[3] != ' ') return;       // 排除 .botxxx（须是 .bot 或 .bot 空格…）
        std::lock_guard<std::mutex> lk(botProbeMu_);
        lastBotProbe_[msg.platform + ":" + msg.targetId] = nowEpoch();
    }

    /// 按各骰系 .bot 横幅的「不可修改部分」判断一段文本是否是骰子回执。
    /// 可自定义的文字（骰名/帮助行等）不参与判断：
    ///   原版 Dice!   → 固定含 "Dice! by 溯洄"（署名不可改）
    ///   Dice!Next    → 固定含 "Dice!Next By"（本系其他骰）
    ///   OlivaDice    → 固定含 "OlivaDice By lunzhiPenxil"
    ///   SealDice     → 仅 "SealDice" 一词固定 → 按格式判断：行内 "SealDice" 后紧跟
    ///                  语义化版本号（如 1.5.1 / v1.4.2+20251010），避免聊天里提到
    ///                  “SealDice”两个字就误判。
    /// 返回骰系名；非骰子回执返回空串。
    static std::string classifyDiceBanner(const std::string& s) {
        if (s.size() < 8 || s.size() > 2048) return "";
        if (s.find("Dice!Next By") != std::string::npos) return "Dice!Next";
        if (s.find("Dice! by \xE6\xBA\xAF\xE6\xB4\x84") != std::string::npos) return "Dice!";   // 溯洄
        if (s.find("OlivaDice By lunzhiPenxil") != std::string::npos) return "OlivaDice";
        static const std::regex sealRe(R"(SealDice\s+v?\d+\.\d+(\.\d+)?)");
        if (std::regex_search(s, sealRe)) return "SealDice";
        return "";
    }

    /// 被动探测：群里其他账号发出骰子横幅（多半是回应某人的 .bot）→ 登记进骰娘名单。
    /// 之后用户 @该账号+指令 时本骰静默，不再把它当代骰目标。
    void detectDiceBot(const Message& msg) {
        if (msg.type != MessageType::kGroup || msg.senderId.empty()) return;
        if (!msg.selfId.empty() && msg.senderId == msg.selfId) return;   // 自己的回执不记
        // 横幅通常在 rawContent/displayContent（content 可能被剥前缀），几路都看。
        std::string kind = classifyDiceBanner(msg.content);
        if (kind.empty()) kind = classifyDiceBanner(msg.rawContent);
        if (kind.empty()) kind = classifyDiceBanner(msg.displayContent);
        if (kind.empty()) return;
        const bool known = isDiceBot(msg.senderId);
        // 横幅须紧跟在一次真实 .bot 探测之后（默认 2 秒内）才登记，否则有人把
        // 骰娘的 .bot 回执复制粘贴出来也会被误识别为骰娘。
        {
            std::lock_guard<std::mutex> lk(botProbeMu_);
            auto it = lastBotProbe_.find(msg.platform + ":" + msg.targetId);
            if (it == lastBotProbe_.end() || nowEpoch() - it->second > diceBotProbeWindow()) {
                if (known) return;
                DICE_LOG_INFO("骰娘探测：账号 {} 的横幅未紧跟 .bot 探测（{}），忽略",
                              msg.senderId, kind);
                return;
            }
        }
        if (!known) {
            banlistAdd(0, 2, msg.senderId, kind);
            DICE_LOG_INFO("骰娘探测：账号 {} 识别为 {}（已登记骰娘名单）", msg.senderId, kind);
        }
        // 只在有效的 .bot 回执时预取该成员资料。复用适配器的异步查询和限频，离群时不再请求。
        if (msg.platform == "onebot_v11" && diceSettingsFor(msg).value("listen_other_dice_kick", false)) {
            if (const auto adapter = adapters_.getAdapter(msg.adapterId);
                adapter && adapter->canQueryMemberRole(msg.targetId, msg.senderId))
                adapter->refreshMemberRole(msg.targetId, msg.senderId);
        }
    }

    /// Read a group setting by explicit platform+group (for event handlers that
    /// don't have a Message, e.g. the入群 welcome trigger).
    std::string groupSettingValue(const std::string& platform, const std::string& groupId,
                                  const std::string& key, const std::string& adapterId = {}) const {
        Message m; m.platform = platform; m.targetId = groupId; m.adapterId = adapterId;
        m.type = MessageType::kGroup;
        return getGroupSetting(m, key);
    }

    /// Whether a user is on the blacklist (used by the join退群 check).
    bool isUserBlacklisted(const std::string& userId) const { return banlistHas(0, 0, userId); }

    /// .bot-off / locked check by explicit platform+group (for event handlers).
    bool isGroupDisabledFor(const std::string& platform, const std::string& groupId,
                            const std::string& adapterId = {}) const {
        Message m; m.platform = platform; m.targetId = groupId; m.adapterId = adapterId;
        m.type = MessageType::kGroup;
        return isGroupDisabled(m);
    }

    /// Effective blacklist-quit level for a group: per-group group_settings
    /// "blacklistQuitLevel" overrides the global config dice.blacklist_quit_level
    /// (default "member"). One of {"member","admin"}.
    std::string blacklistQuitLevel(const std::string& platform, const std::string& groupId,
                                   const std::string& adapterId = {}) const {
        std::string lvl = groupSettingValue(platform, groupId, "blacklistQuitLevel", adapterId);
        if (lvl.empty()) {
            try { lvl = cfg_.get<std::string>("dice/blacklist_quit_level", std::string("member")); }
            catch (...) { lvl = "member"; }
        }
        return (lvl == "admin") ? "admin" : "member";
    }

    /// True if @p content is a command whose @-mention is a player argument
    /// rather than a bot selector (so the anti-chaos gate must not silence it).
    /// `.group ban @成员` 等：@ 的是被处置的成员，不是在指定骰娘。
    static bool isGroupMemberCommand(const std::string& word, const std::string& sub) {
        return word == "group" && (sub == "ban" || sub == "kick" || sub == "card" || sub == "title");
    }
    bool consumesAtTarget(const std::string& content) const {
        auto body = commandBody(content);
        if (!body) return false;                         // not a configured command prefix
        std::string cmd = toLower(*body);
        // Commands whose @ targets a player (not a bot selector): card view (.pc),
        // checks (.ra/.rc/.rav/.rcv/.sc) and代骰-capable rolls (.rb/.rp/.ww/.dx/.en
        // and plain .r/.rh/.rs). These consume the @ as a 代骰/检定 target.
        if (cmd.rfind("pc", 0) == 0 || cmd.rfind("ra", 0) == 0 || cmd.rfind("rc", 0) == 0 ||
            cmd.rfind("rb", 0) == 0 || cmd.rfind("rp", 0) == 0 || cmd.rfind("sc", 0) == 0 ||
            cmd.rfind("rx", 0) == 0 ||   // .rx 心理学暗骰：@ 的是被检定的调查员
            cmd.rfind("ba", 0) == 0 ||   // .ba/.bav BRP 检定/对抗：@ 的是被检定者
            cmd.rfind("ww", 0) == 0 || cmd.rfind("dx", 0) == 0 || cmd.rfind("en", 0) == 0)
            return true;
        // .coc7r reassure/show/migrate @p：@ 的是被安抚/查看/转换的调查员
        if (cmd.rfind("coc7r", 0) == 0 || cmd.rfind("c7r", 0) == 0) {
            const auto sub = toLower(trim(cmd.substr(cmd.rfind("coc7r", 0) == 0 ? 5 : 3)));
            for (const auto* word : {"reassure", "show", "status", "migrate"})
                if (sub.rfind(word, 0) == 0) return true;
        }
        // .team new 甲队 @成员 / .ri @成员：@ 的是队员与先攻单位
        if (cmd.rfind("team", 0) == 0 || (cmd.rfind("ri", 0) == 0 && (cmd.size() == 2 || !std::isalpha(static_cast<unsigned char>(cmd[2]))))) return true;
        const auto [word, rest] = splitCommand(cmd);
        const auto sub = splitCommand(trim(rest)).first;
        if (word == "trust" || isFavorCmd(cmd) ||
            (word == "admin" && (sub == "add" || sub == "del")) ||
            (word == "admin" && sub == "isban") || isGroupMemberCommand(word, sub) ||
            (word == "user" && (sub == "trust" || sub == "state" || sub == "tojson" || sub == "diss"))) return true;
        // Plain roll: 'r' followed by a roll-ish char (so ".r3d6 @p"/".rh @p" count,
        // but ".reply" does not — its @ is treated as a bot selector).
        if (!cmd.empty() && (cmd[0] == 'r' || cmd[0] == 'h')) {
            if (cmd.size() == 1) return true;
            char c = cmd[1];
            if (c == ' ' || c == '#' || c == '(' || c == '+' || c == '-' ||
                c == 'd' || c == 'D' || c == 'h' || c == 's' ||
                std::isdigit(static_cast<unsigned char>(c))) return true;
        }
        return false;
    }

    /// Whether the message's group is turned off (.bot off / web admin).
    /// Private chats are never disabled. Public so the message loop can also
    /// suppress custom replies for disabled groups.
    bool isGroupDisabled(const Message& msg) const {
        if (msg.type == MessageType::kPrivate || msg.targetId.empty()) return false;
        return isGroupLocked(msg) || getGroupSetting(msg, "enabled") == "0";
    }

    /// Whether the group is HARD-locked from the web admin (彻底禁用): even .bot
    /// is silent; only the web panel can lift it.
    bool isGroupLocked(const Message& msg) const {
        if (msg.type == MessageType::kPrivate || msg.targetId.empty()) return false;
        return getGroupSetting(msg, "locked") == "1";
    }

    /// Black/white-list gate: blacklisted user (anywhere) or group → ignore
    /// completely; in whitelist-only mode, non-whitelisted groups are ignored.
    /// Checked in the message loop BEFORE any handling (incl. custom replies).
    bool isBlocked(const Message& msg) const {
        if (banlistHas(0, 0, msg.senderId)) return true;                 // blacklisted user
        if (msg.type != MessageType::kPrivate && !msg.targetId.empty()) {
            if (banlistHas(1, 0, msg.targetId)) return true;            // blacklisted group
            if (whitelistOnly() && !banlistHas(1, 1, msg.targetId) && licenseState(msg) != "granted") return true;
            // 退群宣言已发出（随机延时退群中）→ 本群禁止响应一切指令。
            if (getGroupSetting(msg, "leaving") == "1") return true;
        }
        return false;
    }

    /// Whether a group is on the blacklist (云黑群组) — used to auto-leave on join.
    bool isGroupBanned(const std::string& groupId) const { return banlistHas(1, 0, groupId); }
    /// Whether a user is on the whitelist (whiteqq) — used for invite审批 whitelist policy.
    bool isUserWhitelisted(const std::string& userId) const { return banlistHas(0, 1, userId); }

    // A license is deliberately not a whitegroup entry. Never inherit a shared
    // legacy setting: permission belongs only to this platform/account/group.
    std::string licenseState(const Message& m) const {
        if (m.adapterId.empty() || m.targetId.empty() || !db_.getStorage()) return {};
        namespace orm = sqlite_orm;
        auto rows = db_.getStorage()->get_all<GroupAccountSettingRow>(orm::where(
            orm::c(&GroupAccountSettingRow::adapterId) == m.adapterId and
            orm::c(&GroupAccountSettingRow::platform) == m.platform and
            orm::c(&GroupAccountSettingRow::groupId) == m.targetId and
            orm::c(&GroupAccountSettingRow::key) == std::string("groupLicense")), orm::limit(1));
        return rows.empty() ? std::string() : rows.front().value;
    }
    bool licenseOption(const Message& m, const char* option) const {
        return whitelistOnly() && scoped_settings::resolveSection(cfg_.getAll(), "events", m.platform, m.adapterId).value(option, false);
    }
    bool licenseActorTrusted(const Message& m) const {
        if (m.senderId.empty() || m.senderId == "0" || m.senderId == m.selfId || isUserBlacklisted(m.senderId)) return false;
        if (isMaster(m)) return true;
        // Like other privilege checks, never trust a mapped public QQ number in an official group.
        if (m.platform == "qq_official" && m.type == MessageType::kGroup) return false;
        return isUserWhitelisted(m.senderId) || getTrust(m.platform, m.senderId) >= 1;
    }
    bool licenseGroupAvailable(const Message& m) const {
        return !m.adapterId.empty() && !m.targetId.empty() && !isGroupBanned(m.targetId) &&
            !isGroupDisabled(m) && getGroupSetting(m, "leaving") != "1" && getGroupSetting(m, "left") != "1" &&
            getGroupSetting(m, "__removed") != "1";
    }
    void writeLicense(const Message& m, const std::string& state) {
        setAccountGroupSetting(*db_.getStorage(), m.adapterId, m.platform, m.targetId,
            m.extra.is_object() ? m.extra.value("__identity_native_target", std::string()) : "", "groupLicense", state);
    }
    void grantJoinedGroup(const Message& actor, const char* option) {
        std::lock_guard lock(groupPresenceMutex());
        if (licenseOption(actor, option) && licenseGroupAvailable(actor) && licenseActorTrusted(actor))
            writeLicense(actor, "granted");
    }
    std::optional<std::string> handleGroupAuthorization(const Message& msg, std::optional<Locale> forced = {}) {
        // Most incoming messages are not authorization requests. Avoid copying the command-prefix
        // configuration for all of them; the full parser below still enforces an exact command.
        constexpr std::string_view keyword = "authorize";
        if (std::search(msg.content.begin(), msg.content.end(), keyword.begin(), keyword.end(),
            [](unsigned char a, char b) { return (a >= 'A' && a <= 'Z' ? a + ('a' - 'A') : a) == b; }) == msg.content.end())
            return std::nullopt;
        auto body = commandBody(msg.content);
        if (!body) return std::nullopt;
        auto [word, args] = splitCommand(*body);
        if (toLower(word) != "authorize") return std::nullopt;
        if (msg.fromSelf || msg.adapterId.empty() || msg.senderId.empty() || msg.senderId == msg.selfId ||
            isUserBlacklisted(msg.senderId) || isForAnotherBot(msg) || !db_.getStorage()) return "";
        const bool remote = msg.type == MessageType::kPrivate;
        if (!remote && msg.type != MessageType::kGroup) return "";
        const bool master = isMaster(msg);
        Message group = msg;
        group.type = MessageType::kGroup;
        std::istringstream in(args);
        std::string arg, excess;
        in >> arg;
        const bool revoke = arg == "revoke";
        if (revoke) { arg.clear(); in >> arg; }
        if (remote) { group.targetId = arg; group.extra = json::object(); }
        const auto loc = forced.value_or(resolver_.resolve(msg));
        auto tr = [&](const char* key) { return i18n_.tr(loc, std::string("group_license.") + key); };
        if (legacyEventHook_ && !revoke && !group.targetId.empty() && licenseState(group) != "granted") {
            json event = {{"aimGroup", group.targetId}, {"aim_gid", group.targetId}, {"AttachInfo", trim(remote ? splitCommand(args).second : args)}};
            if (legacyEventHook_("GroupAuthorize", msg, event))
                return event.contains("msg_reply") && event["msg_reply"].is_string() ? event["msg_reply"].get<std::string>() : std::string();
        }
        if (!licenseOption(group, "group_license_command") && !(master && revoke)) return std::nullopt;
        if (remote && !master) return "";
        if (!remote && !licenseGroupAvailable(group)) return "";
        if ((remote && arg.empty()) || (!remote && !arg.empty()) || (in >> excess)) return tr("usage");
        {
            std::lock_guard lock(groupPresenceMutex());
            const auto state = licenseState(group);
            if (revoke && master) {
                if (!state.empty()) writeLicense(group, "");
                if (!getGroupSetting(group, "licenseRosterCheck").empty())
                    setGroupSettingFor(group.platform, group.targetId, "licenseRosterCheck", "", group.adapterId);
                return tr("revoked");
            }
            if (!licenseGroupAvailable(group)) return "";
            if (revoke) return i18n_.tr(loc, "gate.not_master");
            if (state == "granted" || banlistHas(1, 1, group.targetId)) return tr("already");
            if (remote && state.rfind("pending:", 0) != 0) return tr("no_request");
            if (master || licenseActorTrusted(msg)) { writeLicense(group, "granted"); return tr("granted"); }
            const auto now = std::time(nullptr);
            if (state.rfind("pending:", 0) == 0 && now - std::atoll(state.c_str()+8) < 86400) return tr("pending");
            writeLicense(group, "pending:" + std::to_string(now));
        }
        notifyMasters({"group_license_request", "群使用许可申请", dice::notice::groupIdentity(
                groupSettingValue(group.platform, group.targetId, "name", group.adapterId), group.targetId) +
            "的用户" + dice::notice::named(personNameOf(msg, msg.senderId), msg.senderId) + "申请使用骰娘。可在此骰号私聊发送 .authorize " + group.targetId + " 批准。", 1}, msg.adapterId);
        return tr("pending");
    }
    /// All black/white-list rows (for WebUI 管理 + JS seal.ban.getList/getUser）。
    std::vector<BanlistRow> banlistAll() const {
        auto* st = db_.getStorage(); std::vector<BanlistRow> v;
        if (st) try { v = st->get_all<BanlistRow>(); } catch (...) {}
        return v;
    }
    /// One blacklist entry's reason (user 黑名单)；不在名单返回 nullopt。供 JS getUser。
    std::optional<std::string> banReason(int type, int list, const std::string& id) const {
        auto* st = db_.getStorage(); if (!st) return std::nullopt;
        try { namespace orm = sqlite_orm;
            auto rows = st->get_all<BanlistRow>(orm::where(
                orm::c(&BanlistRow::targetType) == type and orm::c(&BanlistRow::listType) == list and
                orm::c(&BanlistRow::targetId) == id));
            if (!rows.empty()) return rows.front().reason;
        } catch (...) {}
        return std::nullopt;
    }
    /// Public wrapper for Master check by (platform,id) — used by the invite审批 whitelist policy.
    bool isMasterUser(const std::string& platform, const std::string& id) const { return isMaster(platform, id); }
    /// 网页后台按真实 QQ 判定权限：任一平台的骰主名单里有它即为 Master，否则取 QQ 平台上的信任等级。
    int panelTrustOfQQ(const std::string& qq) const {
        if (qq.empty()) return kTrustNormal;
        if (isMasterAnyPlatform(qq)) return kTrustMaster;
        int level = kTrustNormal;
        for (const char* platform : {"onebot_v11", "milky"}) level = (std::max)(level, getTrust(platform, qq));
        return level;
    }

    /// 解析规则 mod 的属性模板 model/*.xml（原版 Dice! 的 <property>/<any name alias>），
    /// 把属性别名并入全局同义词表 → .st/.ra 认得该规则系统的属性名（如 .st STR50 → 力量）。
    /// 扫 data/mod 与 data/rulepacks（含包内 lua/.../model/）。返回注册的别名数。
    /// text='javascript'/'dicexp' 仅转换纯数值表达式，不执行模型脚本；规则包
    /// 自己声明的 computed/defaultsComputed 仍优先于这些旧模板。
    static int loadModelTemplates() {
        namespace fs = std::filesystem; std::error_code ec; int n = 0;
        derivedRegistry().clear();   // 重载时不累积（alias 由 resetAliases 另清）
        // 先播内置派生（闪避=敏捷/2 等），规则 mod/包可覆盖同名条目。
        for (auto& [k, v] : builtinDerived()) derivedRegistry()[CharacterCardStore::canonicalUnlocked(k)] = v;
        for (const auto& root : {fs::path("data/mod"), fs::path("data/rulepacks")})
            for (const auto& file : legacy_model::orderedFiles(root)) {
                std::error_code error;
                if (fs::file_size(file, error) > 4 * 1024 * 1024 || error) {
                    DICE_LOG_WARN("模型「{}」不可读或超过 4 MiB，已跳过。", u8str(file)); continue;
                }
                std::ifstream input(file, std::ios::binary);
                const std::string text((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
                const auto document = legacy_model::parse(text);
                for (const auto& warning : document.warnings) DICE_LOG_WARN("模型「{}」：{}", u8str(file), warning);
                for (const auto& property : document.properties) {
                    std::vector<std::string> names = {property.name};
                    std::string alias;
                    for (const char c : property.alias + "/") {
                        if (c != '/') { alias += c; continue; }
                        alias = trim(alias);
                        if (!alias.empty()) { CharacterCardStore::registerAlias(alias, property.name); names.push_back(alias); ++n; }
                        alias.clear();
                    }
                    if (!property.formula.empty()) for (const auto& name : names) {
                        derivedRegistry()[name] = property.formula;
                        derivedRegistry()[CharacterCardStore::canonicalUnlocked(name)] = property.formula;
                    }
                }
            }
        n += loadJsGameSystems();   // seal.gameSystem.newTemplate 的属性别名/衍生
        return n;
    }

    /// seal.gameSystem 模板原文（main.cpp 从 jsMod 注入），含 alias/defaultsComputed。
    static std::vector<std::string>& jsGameSystemTemplates() { static std::vector<std::string> v; return v; }
    /// jsMod 重载后重新同步 gameSystem 属性模板（重设原文 + 重扫 model.xml/JS 别名衍生）。
    static void reloadJsGameSystems(std::vector<std::string> tpls) {
        LogOperation operation(DICE_LOG_SOURCE, "rules", "sync_js_templates");
        std::unique_lock<std::shared_mutex> lk(rulesLock());
        operation.phase("rules_lock_acquired");
        jsGameSystemTemplates() = std::move(tpls);
        loadModelTemplates();
        operation.detail("templates=" + std::to_string(jsGameSystemTemplates().size()));
    }
    /// 解析 JS 规则插件的 gameSystem 模板（JSON 或 YAML）：alias→同义词表、defaultsComputed→衍生值。
    static int loadJsGameSystems() {
        int n = 0;
        // SealDice rollVM 表达式→本程序 computed DSL：去 $ 临时变量/字符串；含函数调用(name()) 放弃。
        auto translateGame = [](std::string s) -> std::string {
            auto t0 = s.find_first_not_of(" \t\r\n");
            s = (t0 == std::string::npos) ? "" : s.substr(t0, s.find_last_not_of(" \t\r\n") - t0 + 1);
            if (s.empty() || s.find('$') != std::string::npos || s.find('"') != std::string::npos
                || s.find('\'') != std::string::npos || s.find('?') != std::string::npos
                || s.find('{') != std::string::npos) return "";
            for (size_t i = 0; i + 1 < s.size(); ++i)   // 字母后紧跟 '(' = 函数调用 → 放弃
                if (s[i + 1] == '(' && (std::isalpha((unsigned char)s[i]) || (unsigned char)s[i] >= 0x80)) return "";
            return s;
        };
        auto regAlias = [&](const std::string& canon, const std::vector<std::string>& aliases) {
            for (auto& a : aliases) if (!a.empty() && a != canon) { CharacterCardStore::registerAlias(a, canon); ++n; }
        };
        for (auto& tpl : jsGameSystemTemplates()) {
            bool done = false;
            try {   // 先按 JSON（newTemplate）
                json j = json::parse(tpl);
                if (j.is_object()) {
                    if (j.contains("alias") && j["alias"].is_object())
                        for (auto& [canon, arr] : j["alias"].items()) {
                            std::vector<std::string> al;
                            if (arr.is_array()) for (auto& a : arr) { if (a.is_string()) al.push_back(a.get<std::string>()); }
                            else if (arr.is_string()) al.push_back(arr.get<std::string>());
                            regAlias(canon, al);
                        }
                    if (j.contains("defaultsComputed") && j["defaultsComputed"].is_object())
                        for (auto& [name, expr] : j["defaultsComputed"].items())
                            if (expr.is_string()) { std::string d = translateGame(expr.get<std::string>()); if (!d.empty()) derivedRegistry()[name] = d; }
                    done = true;
                }
            } catch (...) {}
            if (done) continue;
            try {   // 再按 YAML（newTemplateByYaml）
                YAML::Node y = YAML::Load(tpl);
                if (y["alias"] && y["alias"].IsMap())
                    for (auto it = y["alias"].begin(); it != y["alias"].end(); ++it) {
                        std::string canon = it->first.as<std::string>("");
                        std::vector<std::string> al;
                        if (it->second.IsSequence()) for (auto&& a : it->second) al.push_back(a.as<std::string>(""));
                        else if (it->second.IsScalar()) al.push_back(it->second.as<std::string>(""));
                        regAlias(canon, al);
                    }
                if (y["defaultsComputed"] && y["defaultsComputed"].IsMap())
                    for (auto it = y["defaultsComputed"].begin(); it != y["defaultsComputed"].end(); ++it) {
                        std::string name = it->first.as<std::string>(""), d = translateGame(it->second.as<std::string>(""));
                        if (!name.empty() && !d.empty()) derivedRegistry()[name] = d;
                    }
            } catch (...) {}
        }
        return n;
    }

    // ─── 规则包注册表（P2：.set 切换 + WebUI 管理）─────────────
    struct RulePack {
        std::string name, fullName, version, file, dir, author;
        std::string mechanics; // Opt-in native profile; never merged into global defaults.
        std::map<std::string, bool> nativeOptions;
        // 非空表示该规则文件由一个 bundle 统一管理，WebUI 不应把它当独立规则重复展示或编辑。
        std::string ownerBundle, ownerBundleFolder;
        std::vector<std::string> setKeys;
        int diceSides = 0, aliasGroups = 0, computedCount = 0, manualCount = 0;
        bool enabled = true;     // 文件 .json=启用 / .json.disabled=停用
        // 指令层（commands 块）：本规则启用时生效。
        std::vector<std::string> disableCmds;            // 屏蔽的指令（小写）
        std::map<std::string, std::string> cmdAlias;     // 指令别名：输入词→目标指令（.检定→ra）
        // 自定义指令：指令名→输出模板（含 {表达式} DSL 占位）。
        std::map<std::string, std::string> customCmds;
        // 帮助：主题→帮助文本（随规则包分发）。来源 = 包级 help 块 + 各自定义指令的 help 字段。
        std::map<std::string, std::string> helpEntries;
    };
    static std::vector<RulePack>& rulePacks() { static std::vector<RulePack> v; return v; }
    /// 去掉 .disabled 后缀，得到逻辑文件名（coc7.json.disabled → coc7.json）。
    static std::string ruleBaseFile(const std::string& file) {
        const std::string sfx = ".disabled";
        if (file.size() > sfx.size() && file.substr(file.size() - sfx.size()) == sfx)
            return file.substr(0, file.size() - sfx.size());
        return file;
    }
    /// 内置规则包（随包发行、不可删，但可停用）。数据迁移后内置也住 data/rules，故按文件名判定。
    static bool isBuiltinRulePack(const std::string& file) {
        std::string f = ruleBaseFile(file);
        return f == "coc7.json" || f == "dnd.json" || f == "coc7r.json";
    }

    /// 加载 @p dir 下所有规则包(rules/*.json)：① 填充元数据表(供 .set / WebUI)
    /// ② 合并 alias/computed 到全局表。返回加载的规则包数。
    static int loadRulePacks(const std::string& dir,
                             const std::string& ownerBundle = {},
                             const std::string& ownerBundleFolder = {}, bool fallback = false) {
        int n = 0; std::error_code ec;
        if (!std::filesystem::is_directory(dir, ec)) return 0;
        for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
            if (ec || !e.is_regular_file()) continue;
            std::string fname = u8str(e.path().filename());
            // 接受 *.json（启用）和 *.json.disabled（停用，14 字符后缀）。
            bool enabled;
            if (fname.size() > 5 && fname.substr(fname.size() - 5) == ".json") enabled = true;
            else if (fname.size() > 14 && fname.substr(fname.size() - 14) == ".json.disabled") enabled = false;
            else continue;
            if (fallback && std::any_of(rulePacks().begin(),rulePacks().end(),[&](const RulePack& p) {
                return ruleBaseFile(p.file)==ruleBaseFile(fname);
            })) continue; // Persisted edits/disabled copies override shipped defaults.
            try {
                std::ifstream f(e.path(), std::ios::binary);
                std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                json j = json::parse(body);
                int ag = 0, cc = 0;
                // 停用的规则包：只读元数据进列表，不合并 alias/computed（不生效）。
                if (enabled && j.contains("alias") && j["alias"].is_object()) {
                    ag = (int)j["alias"].size();
                    for (auto& [canon, arr] : j["alias"].items())
                        if (arr.is_array()) for (auto& a : arr)
                            if (a.is_string()) CharacterCardStore::registerAlias(a.get<std::string>(), canon);
                } else if (j.contains("alias") && j["alias"].is_object()) {
                    ag = (int)j["alias"].size();
                }
                if (enabled && j.contains("computed") && j["computed"].is_object()) {
                    for (auto& [canon, formula] : j["computed"].items())
                        if (formula.is_string() && !formula.get<std::string>().empty()) {
                            computedRegistry()[canon] = formula.get<std::string>(); ++cc;
                        }
                } else if (j.contains("computed") && j["computed"].is_object()) {
                    cc = (int)j["computed"].size();
                }
                // 技能默认值（"defaults":{"技能":数值}）→ 全局默认值表（可覆盖内置）。
                if (enabled && j.contains("defaults") && j["defaults"].is_object())
                    for (auto& [nm, val] : j["defaults"].items())
                        if (val.is_number_integer())
                            defaultsRegistry()[CharacterCardStore::canonicalUnlocked(nm)] = val.get<int>();
                // 派生关系（"derived":{"闪避":"敏捷/2"}）→ 规则包派生表（独立于
                // derivedRegistry——后者会被 loadModelTemplates 重建，查询时规则包优先）。
                if (enabled && j.contains("derived") && j["derived"].is_object())
                    for (auto& [nm, expr] : j["derived"].items())
                        if (expr.is_string() && !expr.get<std::string>().empty())
                            rulePackDerivedRegistry()[CharacterCardStore::canonicalUnlocked(nm)] = expr.get<std::string>();
                // 是「规则包」才进注册表（仅 entries 的纯速查手册不算，但其别名/公式已合并）。
                bool isPack = j.contains("set") || j.contains("alias")
                           || j.contains("computed") || j.contains("successLevels");
                if (!isPack) continue;
                RulePack p;
                p.name = j.value("name", u8str(e.path().stem()));
                p.fullName = j.value("fullName", p.name);
                p.version = j.value("version", "");
                p.author = j.value("author", "");
                p.mechanics = j.value("mechanics", "");
                if (j.contains("options") && j["options"].is_object())
                    for (const auto& option : coc7r::options())
                        if (j["options"].contains(option.key) && j["options"][option.key].is_boolean())
                            p.nativeOptions[option.key] = j["options"][option.key].get<bool>();
                p.file = fname;
                p.dir = dir;
                p.ownerBundle = ownerBundle;
                p.ownerBundleFolder = ownerBundleFolder;
                p.enabled = enabled;
                p.aliasGroups = ag; p.computedCount = cc;
                if (j.contains("set") && j["set"].is_object()) {
                    p.diceSides = j["set"].value("diceSides", 0);
                    if (j["set"].contains("keys") && j["set"]["keys"].is_array())
                        for (auto& k : j["set"]["keys"]) if (k.is_string()) p.setKeys.push_back(k.get<std::string>());
                }
                if (j.contains("entries") && j["entries"].is_object()) p.manualCount = (int)j["entries"].size();
                // 指令层：commands.disable[] / commands.alias{输入→目标}。
                if (j.contains("commands") && j["commands"].is_object()) {
                    auto& c = j["commands"];
                    if (c.contains("disable") && c["disable"].is_array())
                        for (auto& d : c["disable"]) if (d.is_string()) p.disableCmds.push_back(toLower(d.get<std::string>()));
                    if (c.contains("alias") && c["alias"].is_object())
                        for (auto& [k, v] : c["alias"].items()) if (v.is_string()) p.cmdAlias[k] = v.get<std::string>();
                    // 自定义指令。值可为字符串(=输出模板) 或 {output:"...",help:"..."} 对象。
                    if (c.contains("add") && c["add"].is_object())
                        for (auto& [k, v] : c["add"].items()) {
                            if (v.is_string()) p.customCmds[k] = v.get<std::string>();
                            else if (v.is_object()) {
                                if (v.contains("output") && v["output"].is_string()) p.customCmds[k] = v["output"].get<std::string>();
                                if (v.contains("help") && v["help"].is_string()) p.helpEntries[k] = v["help"].get<std::string>();  // 
                            }
                        }
                }
                // 包级 help 块（任意主题→帮助文本，随包分发）。
                if (j.contains("help") && j["help"].is_object())
                    for (auto& [k, v] : j["help"].items()) if (v.is_string()) p.helpEntries[k] = v.get<std::string>();
                rulePacks().push_back(std::move(p));
                ++n;
            } catch (...) { DICE_LOG_WARN_EXCEPTION("loading rule file " + u8str(e.path())); }
        }
        return n;
    }
    /// 重新加载规则包：清空注册表 + 把 alias/computed 重置为内置默认 + 重新扫描。
    /// 供 WebUI 导入/删除后热生效。低层加载/重建函数必须使用 Unlocked 查询，
    /// 不得在持有独占锁时再次获取 rulesLock() 的读锁或写锁。
    static int reloadRulePacks(const std::vector<std::string>& dirs) {
        LogOperation operation(DICE_LOG_SOURCE, "rules", "reload");
        std::unique_lock<std::shared_mutex> lk(rulesLock());   // 独占：阻塞所有读者
        operation.phase("rules_lock_acquired");
        rulePacks().clear();
        CharacterCardStore::resetAliases();
        resetComputed();
        resetDefaults();                    // 默认值/派生随规则包重载重建
        rulePackDerivedRegistry().clear();
        operation.phase("defaults_reset");
        int n = 0; for (const auto& d : dirs) n += loadRulePacks(d);
        loadRulePackBundles();   // 重新扫描 data/rulepacks/<包>/（并入各包 rules）
        if (!dirs.empty()) n += loadRulePacks("i18n/rules", {}, {}, true);
        operation.phase("rule_files_loaded");
        loadModelTemplates();    // 规则 mod 的 model/*.xml 属性别名（alias 已被 resetAliases 清空，须重注册）
        operation.detail("packs=" + std::to_string(rulePacks().size()));
        return n;
    }
    /// 按 setKey（如 coc7/dnd/5e）查规则包，**返回副本**（避免重载后指针失效）；无则空。
    static std::optional<RulePack> rulePackByKey(const std::string& key) {
        std::string kl = toLower(key);
        std::shared_lock<std::shared_mutex> lk(rulesLock());
        for (const auto& rp : rulePacks()) {
            if (!rp.enabled) continue;             // 停用的规则包 .set 不可切换
            for (const auto& k : rp.setKeys)
                if (toLower(k) == kl) return rp;   // 拷贝
        }
        return std::nullopt;
    }
    /// 本群当前激活规则系统（group_settings "ruleSystem"）对应的规则包副本，无则空。
    std::optional<RulePack> activeRulePack(const Message& msg) const {
        std::string name = getGroupSetting(msg, "ruleSystem");
        if (name.empty()) {
            auto type = cards_.getValueByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)), "__Type");
            if (type && type->is_string()) name = type->get<std::string>();
        }
        if (name.empty()) return std::nullopt;
        std::shared_lock<std::shared_mutex> lk(rulesLock());
        for (const auto& rp : rulePacks()) {
            if (!rp.enabled) continue;
            if (toLower(rp.name) == toLower(name)) return rp;
            for (const auto& key : rp.setKeys) if (toLower(key) == toLower(name)) return rp;
        }
        return std::nullopt;
    }

    // ── 规则包 bundle = data/rulepacks/<名>/ ─────────────────────
    //   pack.json: {name, version, author, description, setKeys:[..]}
    //   rules/*.json   → 规则文件（现有格式，并入全局 rulePacks()）
    //   helpdoc/*.json → 帮助速查（loadHelpDocs 扫描，标 "<包>/<mod>"）
    //   lua/  js/      → 插件（按群激活 gating，建在「插件分群启停」之上）
    // 整体装卸：删/停用 = 删/改名包目录；目录名带 .disabled 后缀=停用。
    struct RulePackBundle {
        std::string name, version, author, description, dir, folder;
        std::vector<std::string> setKeys;     // 激活键（.set <key>）
        std::vector<std::string> pluginIds;   // 本包拥有的插件 id（"js:.."/"lua:.."），按群激活用
        std::vector<std::string> ruleNames, helpdocFiles, luaNames, jsNames;
        int ruleFiles = 0, cmdCount = 0, helpdocEntries = 0, luaMods = 0, jsPlugins = 0;
        bool enabled = true;
    };
    static std::vector<RulePackBundle>& rulePackBundles() { static std::vector<RulePackBundle> v; return v; }

    /// 各启用规则包的 lua/ 与 js/ 子目录（UTF-8 路径串），供 luaMod/jsMod.setExtraDirs 附加加载。
    static void packPluginDirs(std::vector<std::string>& luaDirs, std::vector<std::string>& jsDirs) {
        namespace fs = std::filesystem; std::error_code ec;
        std::shared_lock<std::shared_mutex> lk(rulesLock());
        for (auto& b : rulePackBundles()) {
            if (!b.enabled) continue;
            std::string lua = b.dir + "/lua", js = b.dir + "/js";
            auto u8p = [](const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); };
            if (fs::is_directory(u8p(lua), ec)) luaDirs.push_back(lua);
            if (fs::is_directory(u8p(js), ec)) jsDirs.push_back(js);
        }
    }

    /// 加载 data/rulepacks/*/：建 bundle 注册表 + 把各启用包的 rules/ 并入 rulePacks()。
    /// helpdoc/ 由 loadHelpDocs() 另扫；lua/js 由各自管理器另扫（main 注入 packOwns）。返回包数。
    /// ⚠️ 修改 rulePacks()，须在无服务期或 rulesLock 写锁下调用。
    static int loadRulePackBundles() {
        namespace fs = std::filesystem; std::error_code ec;
        rulePackBundles().clear();
        if (!fs::is_directory("data/rulepacks", ec)) return 0;
        // Windows 上 path::string() 对非 ASCII 会产出系统码页（非 UTF-8）→ JSON 出代理字符、
        // 前端拿回的 folder 对不上真实目录。统一用 u8string 取 UTF-8。
        auto u8s = [](const fs::path& p) { auto u = p.u8string(); return std::string(u.begin(), u.end()); };
        int n = 0;
        for (auto& e : fs::directory_iterator("data/rulepacks", ec)) {
            if (ec || !e.is_directory()) continue;
            std::string folder = u8s(e.path().filename());
            if (folder.rfind("_imp_", 0) == 0 || folder.rfind("_install_", 0) == 0) continue;  // 忽略异常中断留下的事务目录。
            bool enabled = true; std::string base = folder;
            const std::string sfx = ".disabled";
            if (folder.size() > sfx.size() && folder.substr(folder.size() - sfx.size()) == sfx) {
                enabled = false; base = folder.substr(0, folder.size() - sfx.size());
            }
            RulePackBundle b; b.name = base; b.folder = folder; b.dir = u8str(e.path()); b.enabled = enabled;
            std::error_code fe;
            if (fs::is_regular_file(e.path() / "pack.json", fe)) {
                try {
                    std::ifstream f(e.path() / "pack.json", std::ios::binary);
                    json j = json::parse(f, nullptr, false, true);
                    if (j.is_object()) {
                        b.name = j.value("name", base);
                        b.version = j.value("version", std::string(""));
                        b.author = j.value("author", std::string(""));
                        b.description = j.value("description", j.value("brief", std::string("")));
                        if (j.contains("setKeys") && j["setKeys"].is_array())
                            for (auto& k : j["setKeys"]) if (k.is_string()) b.setKeys.push_back(k.get<std::string>());
                    }
                } catch (...) {}
            }
            if (enabled) {   // rules/ 并入全局 rulePacks()
                size_t before = rulePacks().size();
                b.ruleFiles = loadRulePacks(u8str(e.path() / "rules"), b.name, b.folder);
                for (size_t i = before; i < rulePacks().size(); ++i) {
                    b.cmdCount += (int)rulePacks()[i].customCmds.size() + (int)rulePacks()[i].cmdAlias.size();
                    b.ruleNames.push_back(rulePacks()[i].fullName.empty() ? rulePacks()[i].name : rulePacks()[i].fullName);
                    if (b.setKeys.empty()) for (auto& k : rulePacks()[i].setKeys) b.setKeys.push_back(k);
                }
            }
            if (fs::is_directory(e.path() / "helpdoc", fe))   // 仅计数（实际加载在 loadHelpDocs）
                for (fs::recursive_directory_iterator it(e.path() / "helpdoc", fe), end; it != end; it.increment(fe)) {
                    if (fe) { fe.clear(); continue; }
                    std::error_code ie;
                    if (it->is_regular_file(ie) && it->path().extension() == ".json")
                        try { std::ifstream hf(it->path(), std::ios::binary); json hj = json::parse(hf, nullptr, false, true);
                            if (hj.is_object() && hj.contains("helpdoc") && hj["helpdoc"].is_object()) {
                                b.helpdocEntries += (int)hj["helpdoc"].size();
                                b.helpdocFiles.push_back(u8str(it->path().filename()));
                            }
                        } catch (...) {}
                }
            std::error_code de;
            // pluginIds 用于 gating 比对，须与「实际加载的 mod 名/文件名」(path::string()) 同编码 → 不用 u8s。
            if (fs::is_directory(e.path() / "lua", de))
                for (auto& le : fs::directory_iterator(e.path() / "lua", de)) {
                    if (le.is_directory()) { auto name = u8str(le.path().filename()); ++b.luaMods; b.luaNames.push_back(name); b.pluginIds.push_back("lua:" + name); }
                    else if (le.path().extension() == ".lua") { auto name = u8str(le.path().stem()); ++b.luaMods; b.luaNames.push_back(name); b.pluginIds.push_back("lua:" + name); }
                }
            if (fs::is_directory(e.path() / "js", de))
                for (auto& je : fs::directory_iterator(e.path() / "js", de))
                    if (je.path().extension() == ".js") { auto name = u8str(je.path().filename()); ++b.jsPlugins; b.jsNames.push_back(name); b.pluginIds.push_back("js:" + name); }
            rulePackBundles().push_back(std::move(b));
            ++n;
        }
        return n;
    }

    /// SealDice-style privilege level for the JS subsystem ctx.privilegeLevel:
    /// 100 master / 70 信任 / 60 群主 / 50 管理 / 0 普通。
    int jsPrivilegeLevel(const Message& msg) const {
        if (isMaster(msg)) return 100;
        int t = senderTrust(msg);
        if (t >= 4) return 70;
        std::string role; try { role = msg.extra.value("role", std::string()); } catch (...) {}
        if (role == "owner") return 60;
        if (role == "admin") return 50;
        return 0;
    }
    int legacyTrustLevel(const Message& msg) const { return isMaster(msg) ? (std::max)(4, senderTrust(msg)) : senderTrust(msg); }

    /// Return the body after a configured prefix, or after the forced `.` / `。`
    /// safety prefix for bot controls and dismiss. Used by plugins and routing gates.
    std::optional<std::string> commandBody(const std::string& text) const {
        std::string t = trim(text);
        for (const auto& p : commandPrefixes())
            if (!p.empty() && t.rfind(p, 0) == 0) return trim(t.substr(p.size()));
        return forcedSafetyCommandBody(t);
    }

private:
    // ─── Group settings (.bot on/off, future group management) ──

    std::string getGroupSetting(const Message& msg, const std::string& key) const {
        auto* st = db_.getStorage();
        if (!st) return "";
        try {
            namespace orm = sqlite_orm;
            if (!msg.adapterId.empty()) {
                auto scoped = st->get_all<GroupAccountSettingRow>(
                    orm::where(orm::c(&GroupAccountSettingRow::adapterId) == msg.adapterId
                        and orm::c(&GroupAccountSettingRow::groupId) == msg.targetId
                        and orm::c(&GroupAccountSettingRow::key) == key));
                if (!scoped.empty()) return scoped.front().value;
            }
            auto rows = st->get_all<GroupSettingRow>(
                orm::where(orm::c(&GroupSettingRow::platform) == msg.platform
                    and orm::c(&GroupSettingRow::groupId) == msg.targetId
                    and orm::c(&GroupSettingRow::key) == key));
            if (!rows.empty()) return rows.front().value;
        } catch (...) {}
        return "";
    }
    void setGroupSetting(const Message& msg, const std::string& key, const std::string& value) {
        auto* st = db_.getStorage();
        if (!st) return;
        try {
            namespace orm = sqlite_orm;
            if (!msg.adapterId.empty()) {
                auto rows = st->get_all<GroupAccountSettingRow>(
                    orm::where(orm::c(&GroupAccountSettingRow::adapterId) == msg.adapterId
                        and orm::c(&GroupAccountSettingRow::groupId) == msg.targetId
                        and orm::c(&GroupAccountSettingRow::key) == key));
                if (rows.empty()) {
                    GroupAccountSettingRow r; r.adapterId = msg.adapterId;
                    r.platform = msg.platform; r.groupId = msg.targetId;
                    r.endpointId = msg.extra.value("__identity_native_target", msg.targetId);
                    r.key = key; r.value = value; st->insert(r);
                } else { auto r = rows.front(); r.value = value; st->update(r); }
                return;
            }
            auto rows = st->get_all<GroupSettingRow>(
                orm::where(orm::c(&GroupSettingRow::platform) == msg.platform
                    and orm::c(&GroupSettingRow::groupId) == msg.targetId
                    and orm::c(&GroupSettingRow::key) == key));
            if (rows.empty()) {
                GroupSettingRow r;
                r.platform = msg.platform; r.groupId = msg.targetId; r.key = key; r.value = value;
                st->insert(r);
            } else { auto r = rows.front(); r.value = value; st->update(r); }
        } catch (...) {}
    }

public:
    // ── 插件分群启停（地基；JS/Lua 通用）──────────────────────────
    // 默认：全局启用的插件在所有群生效；某群可单独禁用之。插件 id 形如 "js:<名>"/"lua:<名>"。
    // 存 group_settings 的 "pluginsOff"（\n 分隔的 id 列表）。私聊不 gating。
    std::vector<std::string> disabledPluginsInGroup(const std::string& platform, const std::string& group,
                                                    const std::string& adapterId = {}) const {
        Message m; m.platform = platform; m.targetId = group; m.adapterId = adapterId;
        std::string raw = getGroupSetting(m, "pluginsOff");
        std::vector<std::string> out; std::string cur;
        for (char c : raw) { if (c == '\n') { if (!cur.empty()) out.push_back(cur); cur.clear(); } else cur += c; }
        if (!cur.empty()) out.push_back(cur);
        return out;
    }
    bool isPluginEnabledInGroup(const std::string& platform, const std::string& group,
                                const std::string& pluginId, const std::string& adapterId = {}) const {
        return isPluginAllowedInGroup(platform, group, adapterId)
            && isPluginSelectedInGroup(platform, group, pluginId, adapterId);
    }
    bool isPluginAllowedInGroup(const std::string& platform, const std::string& group,
                                const std::string& adapterId = {}) const {
        Message context;
        context.type = MessageType::kGroup; context.platform = platform;
        context.targetId = group; context.adapterId = adapterId;
        return groupFeatureEnabled(context, "plugin") && !isGroupLocked(context);
    }
    // Stored per-plugin selection, independent of the temporary master switch.
    bool isPluginSelectedInGroup(const std::string& platform, const std::string& group,
                                 const std::string& pluginId, const std::string& adapterId = {}) const {
        // pack-bound 插件（属于某规则包）→ 仅在本群激活了该包对应规则系统时生效。
        // 群的 ruleSystem 存的是「激活规则的名字」；该规则的 setKeys 与本包 setKeys 有交集 = 包已激活。
        {
            std::shared_lock<std::shared_mutex> lk(rulesLock());
            for (auto& b : rulePackBundles()) {
                if (std::find(b.pluginIds.begin(), b.pluginIds.end(), pluginId) == b.pluginIds.end()) continue;
                if (!b.enabled) return false;
                if (group.empty()) return false;  // bundle 依赖群规则，私聊没有激活上下文，不能越界生效。
                std::string active = groupSettingValue(platform, group, "ruleSystem", adapterId);
                if (active.empty()) return false;   // 本群未激活任何规则 → 包插件不生效
                for (auto& k : b.setKeys) if (k == active) return true;   // 兼容：ruleSystem 直接是 setKey
                for (auto& rp : rulePacks()) {       // 常规：ruleSystem=规则名 → 查其 setKeys
                    if (rp.name != active) continue;
                    for (auto& sk : rp.setKeys) for (auto& bk : b.setKeys) if (sk == bk) return true;
                    break;
                }
                return false;   // 包未在本群激活 → 其插件不生效
            }
        }
        if (group.empty()) return true;   // 独立插件在私聊保持原行为。
        // free 插件：默认全局启用，群黑名单可单独禁用。
        for (auto& d : disabledPluginsInGroup(platform, group, adapterId)) if (d == pluginId) return false;
        return true;
    }

    /// 返回插件所属规则包（显示名、目录名）。独立插件返回空。
    static std::optional<std::pair<std::string, std::string>> pluginOwnerBundle(const std::string& pluginId) {
        std::shared_lock<std::shared_mutex> lk(rulesLock());
        for (const auto& b : rulePackBundles())
            if (std::find(b.pluginIds.begin(), b.pluginIds.end(), pluginId) != b.pluginIds.end())
                return std::make_pair(b.name, b.folder);
        return std::nullopt;
    }
    /// 返回某个 .set 激活键当前属于哪个规则/规则包，用于导入前拒绝歧义冲突。
    static std::optional<std::string> ruleSetKeyOwner(const std::string& key) {
        const std::string wanted = toLower(key);
        std::shared_lock<std::shared_mutex> lk(rulesLock());
        for (const auto& b : rulePackBundles())
            for (const auto& k : b.setKeys) if (toLower(k) == wanted) return b.name;
        for (const auto& rp : rulePacks())
            for (const auto& k : rp.setKeys) if (toLower(k) == wanted) return rp.fullName.empty() ? rp.name : rp.fullName;
        return std::nullopt;
    }
    // seal.vars ↔ 人物卡桥接（JS 规则插件用无$前缀属性名读写玩家卡 = .st/.ra 同一份卡）。
    // 私聊 scope=""，群聊 scope=群号；getAttr/setAttr 内部按规范名(canonical)解析。
    bool jsCardGet(const std::string& /*platform*/, const std::string& userId,
                   const std::string& groupId, const std::string& attr, long long& out) {
        const std::string scope = groupId.empty() ? std::string() : groupId;
        if (auto v = cards_.getAttr(userId, scope, attr)) { out = *v; return true; }
        return false;
    }
    void jsCardSet(const std::string& /*platform*/, const std::string& userId,
                   const std::string& groupId, const std::string& attr, long long val) {
        const std::string scope = groupId.empty() ? std::string() : groupId;
        cards_.setAttr(userId, scope, attr, static_cast<int>(val));
    }
    // 读关联/表达式属性原文（.st 物防='dex+1' 存的），供 seal.vars.strGet。
    bool jsCardGetStr(const std::string& /*platform*/, const std::string& userId,
                      const std::string& groupId, const std::string& attr, std::string& out) {
        const std::string scope = groupId.empty() ? std::string() : groupId;
        auto expressions = cards_.getExpressionsByName(userId, cards_.boundCard(userId, scope));
        std::string v;
        if (auto it = expressions.find(CharacterCardStore::canonical(attr)); it != expressions.end()) v = it->second;
        else v = getUserSettingOf(userId, scope, "sattr:" + CharacterCardStore::canonical(attr));
        if (v.empty()) return false;
        out = v; return true;
    }

    void setPluginEnabledInGroup(const std::string& platform, const std::string& group,
                                 const std::string& pluginId, bool enabled,
                                 const std::string& adapterId = {}) {
        if (group.empty() || pluginId.empty()) return;
        auto cur = disabledPluginsInGroup(platform, group, adapterId);
        bool present = std::find(cur.begin(), cur.end(), pluginId) != cur.end();
        if (enabled && present) cur.erase(std::remove(cur.begin(), cur.end(), pluginId), cur.end());
        else if (!enabled && !present) cur.push_back(pluginId);
        else return;   // 无变化
        std::string joined; for (auto& s : cur) { if (!joined.empty()) joined += '\n'; joined += s; }
        Message m; m.platform = platform; m.targetId = group; m.adapterId = adapterId;
        setGroupSetting(m, "pluginsOff", joined);
    }

    // .plugin —— 群主/管理员分群启停插件。
    // ─── .system —— 系统信息 / 运行统计 (仅骰主) ──────────
    //   .system info    系统硬件信息 + 占用率
    //   .system stats   运行时长 / 指令数 / 好友 / 群 / 玩家 / 群记录数
    std::optional<std::string> tryHandleSystem(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("system", 0) != 0) return std::nullopt;
        if (cmd.size() > 6 && cmd[6] != ' ' && cmd[6] != '\t') return std::nullopt;  // 整词
        if (!isMaster(msg)) return std::string();   // 骰主专用，非骰主静默
        std::string sub = toLower(trim(cmd.substr(6)));
        if (sub == "info") {
            auto si = sysinfo::gather();
            std::string cpu = (si.cpuLoadPct < 0) ? "?" : fmtOneDecimal(si.cpuLoadPct);
            return i18n_.tr(loc, "system.info", {
                {"os", si.os},
                {"cores", std::to_string(si.cpuCores)},
                {"cpu", cpu},
                {"memused", std::to_string(si.memUsedMB)},
                {"memtotal", std::to_string(si.memTotalMB)},
                {"memload", std::to_string(si.memLoadPct)},
                {"proc", std::to_string(si.procMemMB)},
            });
        }
        if (sub == "stats") {
            long long uptime = static_cast<long long>(std::time(nullptr)) - utils::getStartupEpoch();
            if (uptime < 0) uptime = 0;
            // 好友：累加各连接适配器（-1 = 未同步）；全为 -1 → 未知
            int friends = -1;
            int groups = 0;
            for (auto& a : adapters_.allAdapters()) {
                if (!a->isConnected()) continue;
                int fc = a->getFriendCount();
                if (fc >= 0) friends = (friends < 0 ? 0 : friends) + fc;
                groups += static_cast<int>(a->getGroupList().size());
            }
            long players = 0, logs = 0;
            try { if (auto* st = db_.getStorage()) players = static_cast<long>(st->count<PlayerProfileRow>()); } catch (...) {}
            try { if (auto* lst = db_.getLogStorage()) logs = static_cast<long>(lst->count<GameLogRow>()); } catch (...) {}
            return i18n_.tr(loc, "system.stats", {
                {"uptime", fmtDuration(uptime)},
                {"cmds", std::to_string(s_cmdCount.load(std::memory_order_relaxed))},
                {"friends", friends < 0 ? i18n_.tr(loc, "system.unknown") : std::to_string(friends)},
                {"groups", std::to_string(groups)},
                {"players", std::to_string(players)},
                {"logs", std::to_string(logs)},
            });
        }
        if (sub == "update" || sub.rfind("update ", 0) == 0 || sub.rfind("update\t", 0) == 0)
            return handleSystemUpdate(loc, msg, trim(sub.substr(6)));
        return i18n_.tr(loc, "system.usage");
    }

    // ─── .system update —— 骰主在聊天里检查、安装更新 ─────────
    //   .system update          检查有没有新版本
    //   .system update install  下载并安装（安装时重启）
    // 检查、下载、安装都由 UpdateService 的工作线程完成；这里只排队，然后用事件
    // 循环定时器每秒看一次状态，有结果时回到发指令的窗口。不另开线程，进程退出时
    // 事件循环停止，挂着的定时器随之作废。
    struct UpdateWatch {
        enum class Stage { check, download };
        Message origin;
        Locale loc;
        AdapterPtr adapter;
        bool install = false;
        Stage stage = Stage::check;
        std::chrono::steady_clock::time_point deadline;
    };
    static bool updateBusyPhase(const std::string& phase) {
        return phase == "checking" || phase == "connecting" || phase == "downloading" ||
               phase == "verifying" || phase == "preparing" || phase == "installing" ||
               phase == "cancelling";
    }
    std::string updatePhaseName(Locale loc, const std::string& phase) {
        if (phase == "checking") return i18n_.tr(loc, "system.update_phase_checking");
        if (phase == "installing") return i18n_.tr(loc, "system.update_phase_installing");
        return i18n_.tr(loc, "system.update_phase_downloading");
    }
    static std::string updateVersionText(const nlohmann::json& version) {
        if (!version.is_object()) return "";
        std::string text = version.value("tag", std::string());
        if (text.empty()) text = version.value("version", std::string());
        const auto build = version.find("build");
        if (build != version.end() && build->is_number_integer() && build->get<long long>() > 0)
            text += " (build " + std::to_string(build->get<long long>()) + ")";
        return text;
    }
    static std::string updateSizeText(const nlohmann::json& status) {
        const auto& latest = status["latest"];
        if (!latest.is_object() || !latest.contains("asset") || !latest["asset"].is_object()) return "?";
        const auto size = latest["asset"].find("size");
        if (size == latest["asset"].end() || !size->is_number()) return "?";
        return fmtOneDecimal(size->get<double>() / (1024.0 * 1024.0));
    }
    // 不能自行安装的原因；空字符串表示可以安装。
    std::string updateInstallBlocked(Locale loc, const nlohmann::json& status) {
        if (status.value("selfUpdateBlockedReason", std::string()) == "container")
            return i18n_.tr(loc, "system.update_container");
        if (!status.value("installSupported", false))
            return i18n_.tr(loc, "system.update_no_installer");
        return "";
    }
    // Android cannot install updates by itself: the core opens the system
    // installer and the update waits for the user to confirm it on the phone.
    static std::string updateKey(const char* key) {
#if defined(__ANDROID__)
        return std::string(key) + "_android";
#else
        return key;
#endif
    }
    std::string updateAvailableText(Locale loc, const nlohmann::json& status) {
        const std::string blocked = updateInstallBlocked(loc, status);
        const auto& latest = status["latest"];
        return i18n_.tr(loc, "system.update_available", {
            {"latest", updateVersionText(latest)},
            {"current", updateVersionText(status["current"])},
            {"url", latest.is_object() ? latest.value("releaseUrl", std::string()) : std::string()},
            {"hint", blocked.empty() ? i18n_.tr(loc, updateKey("system.update_install_hint")) : blocked},
        });
    }

    std::string handleSystemUpdate(Locale loc, const Message& msg, const std::string& arg) {
        const bool install = arg == "install";
        if (!arg.empty() && !install) return i18n_.tr(loc, "system.usage");
        if (!updateControl) return i18n_.tr(loc, "system.update_unavailable");
        const auto adapter = adapters_.getAdapter(msg.adapterId);
        if (!adapter) return i18n_.tr(loc, "system.update_unavailable");

        const nlohmann::json status = updateControl.status();
        const std::string phase = status.value("phase", std::string());
        if (updateWatching_.load() || updateBusyPhase(phase))
            return i18n_.tr(loc, "system.update_busy",
                {{"phase", updatePhaseName(loc, updateBusyPhase(phase) ? phase : "checking")}});
        if (install)
            if (auto blocked = updateInstallBlocked(loc, status); !blocked.empty()) return blocked;

        auto watch = std::make_shared<UpdateWatch>();
        watch->origin = msg;
        watch->loc = loc;
        watch->adapter = adapter;
        watch->install = install;
        std::string error;

        // 安装包已下载好（网页上点过下载，或开启了自动下载）：直接安装。
        const bool staged = status.value("pending", false) &&
            (phase == "staged" || phase == "downloaded" || phase == "scheduled");
        if (install && staged) {
            updateWatching_ = true;
            installUpdateSoon(watch);
            std::string tag = updateVersionText(status["latest"]);
            if (tag.empty()) tag = status.value("pendingTag", std::string());
            return i18n_.tr(loc, updateKey("system.update_installing"), {{"latest", tag}});
        }
        // 刚检查过、已知有新版本：省掉一次检查，直接下载。
        if (install && status.value("updateAvailable", false) && status["latest"].is_object()) {
            if (!updateControl.download(error))
                return i18n_.tr(loc, "system.update_download_failed", {{"error", error}});
            updateWatching_ = true;
            watch->stage = UpdateWatch::Stage::download;
            watch->deadline = std::chrono::steady_clock::now() + std::chrono::minutes(30);
            watchUpdateLater(watch);
            return i18n_.tr(loc, updateKey("system.update_downloading"),
                {{"latest", updateVersionText(status["latest"])}, {"size", updateSizeText(status)}});
        }
        if (!updateControl.check(error))
            return i18n_.tr(loc, "system.update_check_failed", {{"error", error}});
        updateWatching_ = true;
        watch->deadline = std::chrono::steady_clock::now() + std::chrono::minutes(2);
        watchUpdateLater(watch);
        return i18n_.tr(loc, "system.update_checking");
    }

    void watchUpdateLater(std::shared_ptr<UpdateWatch> watch) {
        drogon::app().getLoop()->runAfter(1.0, [this, watch] { stepUpdateWatch(watch); });
    }
    void updateWatchSend(const UpdateWatch& watch, const std::string& text) {
        if (watch.adapter && watch.adapter->isConnected()) watch.adapter->sendReply(watch.origin, text);
    }
    void updateWatchSay(const UpdateWatch& watch, const std::string& key, const I18n::Args& args = {}) {
        updateWatchSend(watch, i18n_.tr(watch.loc, key, args));
    }
    // 安装会重启进程：先让「正在安装」这条回复发出去，两秒后再排安装任务。
    void installUpdateSoon(std::shared_ptr<UpdateWatch> watch) {
        drogon::app().getLoop()->runAfter(2.0, [this, watch] {
            std::string error;
            if (!updateControl.install(error))
                updateWatchSay(*watch, "system.update_install_failed", {{"error", error}});
            updateWatching_ = false;
        });
    }
    void stepUpdateWatch(const std::shared_ptr<UpdateWatch>& watch) {
        const nlohmann::json status = updateControl.status();
        const std::string phase = status.value("phase", std::string());
        const std::string error = status.value("error", std::string());
        const bool timedOut = std::chrono::steady_clock::now() > watch->deadline;
        const auto finish = [&](const std::string& key, const I18n::Args& args = {}) {
            updateWatchSay(*watch, key, args);
            updateWatching_ = false;
        };

        if (watch->stage == UpdateWatch::Stage::check) {
            if (phase == "checking") {
                if (timedOut) return finish("system.update_timeout");
                return watchUpdateLater(watch);
            }
            if (phase == "error") return finish("system.update_check_failed", {{"error", error}});
            if (!status.value("updateAvailable", false) || !status["latest"].is_object())
                return finish("system.update_latest", {{"current", updateVersionText(status["current"])}});
            if (!watch->install || !updateInstallBlocked(watch->loc, status).empty()) {
                updateWatchSend(*watch, updateAvailableText(watch->loc, status));
                updateWatching_ = false;
                return;
            }
            watch->stage = UpdateWatch::Stage::download;
            watch->deadline = std::chrono::steady_clock::now() + std::chrono::minutes(30);
            // 设成「自动下载」时，检查一结束更新服务就自己开始下载了。
            if (!updateBusyPhase(phase)) {
                std::string failed;
                if (!updateControl.download(failed))
                    return finish("system.update_download_failed", {{"error", failed}});
            }
            updateWatchSay(*watch, updateKey("system.update_downloading"),
                {{"latest", updateVersionText(status["latest"])}, {"size", updateSizeText(status)}});
            return watchUpdateLater(watch);
        }

        // 下载阶段。设成「自动安装」时，下载完更新服务会自己排安装任务。
        if (phase == "installing")
            return finish(updateKey("system.update_installing"), {{"latest", updateVersionText(status["latest"])}});
        if (updateBusyPhase(phase)) {
            if (timedOut) return finish("system.update_timeout");
            return watchUpdateLater(watch);
        }
        if (phase == "error" || phase == "cancelled" || !status.value("pending", false))
            return finish("system.update_download_failed", {{"error", error.empty() ? phase : error}});
        updateWatchSay(*watch, updateKey("system.update_installing"), {{"latest", updateVersionText(status["latest"])}});
        installUpdateSoon(watch);
    }
    /// 把秒数格式化为「Xd Yh Zm Ws」（去掉为 0 的高位）。
    static std::string fmtDuration(long long sec) {
        long long d = sec / 86400; sec %= 86400;
        long long h = sec / 3600;  sec %= 3600;
        long long m = sec / 60;    long long s = sec % 60;
        std::string out;
        if (d > 0) out += std::to_string(d) + "d ";
        if (d > 0 || h > 0) out += std::to_string(h) + "h ";
        if (d > 0 || h > 0 || m > 0) out += std::to_string(m) + "m ";
        out += std::to_string(s) + "s";
        return out;
    }
    static std::string fmtOneDecimal(double v) {
        char b[32]; std::snprintf(b, sizeof(b), "%.1f", v); return b;
    }

    // ─── .plugin —— 分群插件启停 ────────────────────────
    //   .plugin list           列出所有插件 + 本群状态
    //   .plugin on/off <名>     启用/停用某插件（按名称或 id 匹配）
    //   .plugin all on/off      批量启停
    std::optional<std::string> tryHandlePlugin(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("plugin", 0) != 0) return std::nullopt;
        // 须是 "plugin" 整词或其后接空白（避免误吃别的 plugin* 指令）。
        if (cmd.size() > 6 && !std::isspace(static_cast<unsigned char>(cmd[6]))) return std::nullopt;
        if (msg.type == MessageType::kPrivate || msg.targetId.empty())
            return i18n_.tr(loc, "plugin.group_only");
        if (!pluginProvider_) return i18n_.tr(loc, "plugin.unavailable");

        auto plugins = pluginProvider_();
        std::string rest = trim(cmd.size() > 6 ? cmd.substr(6) : "");
        auto [subRaw, argRaw] = splitCommand(rest);
        std::string sub = toLower(trim(subRaw));
        std::string arg = trim(argRaw);

        // .plugin / .plugin list —— 任何人可看
        if (sub.empty() || sub == "list") {
            if (plugins.empty()) return i18n_.tr(loc, "plugin.empty");
            std::string list;
            for (auto& p : plugins) {
                std::string state;
                if (!p.enabledGlobal) state = i18n_.tr(loc, "plugin.state.global_off");
                else state = isPluginEnabledInGroup(msg.platform, msg.targetId, p.id, msg.adapterId)
                           ? i18n_.tr(loc, "plugin.state.on") : i18n_.tr(loc, "plugin.state.off");
                if (!list.empty()) list += "\n";
                list += p.name + " [" + state + "]";
            }
            return i18n_.tr(loc, "plugin.list", {{"count", std::to_string(plugins.size())}, {"list", list}});
        }

        // 以下为启停操作 —— 仅群主/管理员/Master
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");

        if (sub == "all") {
            std::string onoff = toLower(trim(splitCommand(arg).first));
            if (onoff != "on" && onoff != "off") return i18n_.tr(loc, "plugin.usage");
            bool en = (onoff == "on");
            for (auto& p : plugins) setPluginEnabledInGroup(msg.platform, msg.targetId, p.id, en, msg.adapterId);
            return i18n_.tr(loc, en ? "plugin.all_on" : "plugin.all_off",
                            {{"count", std::to_string(plugins.size())}});
        }
        if (sub == "on" || sub == "off") {
            if (arg.empty()) return i18n_.tr(loc, "plugin.usage");
            const PluginEntry* found = matchPlugin(plugins, arg);
            if (!found) return i18n_.tr(loc, "plugin.not_found", {{"name", arg}});
            bool en = (sub == "on");
            setPluginEnabledInGroup(msg.platform, msg.targetId, found->id, en, msg.adapterId);
            return i18n_.tr(loc, en ? "plugin.enabled" : "plugin.disabled", {{"name", found->name}});
        }
        return i18n_.tr(loc, "plugin.usage");
    }

    // 按名称或 id 匹配插件：精确 id / 精确名称(不分大小写) / 去前缀(lua:/js:)与扩展名。
    const PluginEntry* matchPlugin(const std::vector<PluginEntry>& plugins, const std::string& q) const {
        std::string ql = toLower(q);
        auto strip = [](std::string s) {
            if (auto c = s.find(':'); c != std::string::npos) s = s.substr(c + 1);
            if (auto d = s.rfind('.'); d != std::string::npos) s = s.substr(0, d);
            return s;
        };
        for (auto& p : plugins) {
            if (p.id == q || toLower(p.name) == ql) return &p;
            if (toLower(strip(p.id)) == ql) return &p;
        }
        return nullptr;
    }

private:
    // ─── 全局 / 外置 / 单群命令停用 (console + 群管词条) ─────────
    /// Global silent mode (原版 console DisabledGlobal): non-trusted users get no
    /// reply at all. From config dice.silent_global (bool).
    bool silentGlobal(const Message& msg) const {
        return diceSettingsFor(msg).value("silent_global", false);
    }
    /// Globally-disabled command names for non-trusted users (原版 DisabledMe/Jrrp/
    /// Draw/Send/Deck). Read from individual config bools dice/disabled_<cmd> (系统设置
    /// 页的开关），兼容旧的 dice/disabled_global 数组形式。
    std::vector<std::string> globalDisabledCmds(const Message& msg) const {
        std::vector<std::string> v;
        static const char* names[] = {"jrrp", "me", "deck", "draw", "send", "help"};
        try {
            const json d = diceSettingsFor(msg);
            for (auto* n : names) {
                std::string key = std::string("disabled_") + n;
                if (d.value(key, false)) v.push_back(n);
            }
            if (d.contains("disabled_global") && d["disabled_global"].is_array())
                for (auto& e : d["disabled_global"]) if (e.is_string()) v.push_back(toLower(e.get<std::string>()));
        } catch (...) {}
        return v;
    }
    /// External mode (原版「停用指令」): built-in commands suppressed, custom replies kept.
    bool groupExternalMode(const Message& msg) const {
        if (msg.type == MessageType::kPrivate || msg.targetId.empty()) return false;
        return getGroupSetting(msg, "externalMode") == "1";
    }
    /// Whether custom replies are disabled in this group (原版「禁用回复」). Public so
    /// the message loop can suppress custom replies.
public:
    bool isReplyDisabledFor(const std::string& platform, const std::string& groupId,
                           const std::string& adapterId = {}) const {
        Message m; m.platform = platform; m.targetId = groupId; m.adapterId = adapterId; m.type = MessageType::kGroup;
        return getGroupSetting(m, "replyDisabled") == "1";
    }
private:
    /// Per-group single-command disable list (原版「禁用jrrp」等), stored as a
    /// comma-separated group_setting "disabledCmds".
    bool groupCmdDisabled(const Message& msg, const std::string& name) const {
        std::string v = getGroupSetting(msg, "disabledCmds");
        if (v.empty()) return false;
        size_t pos = 0;
        while (pos < v.size()) {
            size_t c = v.find(',', pos);
            std::string tok = trim(v.substr(pos, c == std::string::npos ? std::string::npos : c - pos));
            if (tok == name) return true;
            if (c == std::string::npos) break;
            pos = c + 1;
        }
        return false;
    }
    void setGroupCmdDisabled(const Message& msg, const std::string& name, bool on) {
        std::vector<std::string> toks;
        std::string v = getGroupSetting(msg, "disabledCmds");
        size_t pos = 0;
        while (pos < v.size()) {
            size_t c = v.find(',', pos);
            std::string tok = trim(v.substr(pos, c == std::string::npos ? std::string::npos : c - pos));
            if (!tok.empty() && tok != name) toks.push_back(tok);
            if (c == std::string::npos) break;
            pos = c + 1;
        }
        if (on) toks.push_back(name);
        std::string out;
        for (auto& t : toks) { if (!out.empty()) out += ","; out += t; }
        setGroupSetting(msg, "disabledCmds", out);
    }
    /// Check whether a command is blocked (global or per-group). Returns the block
    /// message, or nullopt if allowed. Only the toggleable commands are gated.
    std::optional<std::string> gateCommand(Locale loc, const Message& msg, const std::string& cmdL) {
        std::string head = cmdL.substr(0, cmdL.find(' '));
        if (head == "mrrp" || head == "zrrp") head = "jrrp";   // 同属 jrrp 家族
        // .me has asymmetric group/remote trust rules; its handler owns all gates.
        static const std::set<std::string> kGated = {"jrrp", "draw", "deck", "send", "help", "ob"};
        if (!kGated.count(head)) return std::nullopt;
        // 开关子指令必须放行到 handler，否则关掉后无法在群内恢复。
        if (head == "jrrp" || head == "help") {
            std::string sub = trim(cmdL.substr((std::min)(cmdL.size(), cmdL.find(' ') == std::string::npos ? cmdL.size() : cmdL.find(' ') + 1)));
            if (sub == "on" || sub == "off") return std::nullopt;
        }
        int trust = senderTrust(msg);
        bool privileged = trust >= 4 || isMaster(msg);
        if (!privileged) {
            for (auto& g : globalDisabledCmds(msg)) if (g == head) {
                if (head == "jrrp") return i18n_.tr(loc, "gate.jrrp_global");
                return i18n_.tr(loc, "gate.cmd_global", {{"cmd", head}});
            }
        }
        if (trust < 5 && groupCmdDisabled(msg, head))
            return i18n_.tr(loc, "gate.in_group", {{"cmd", head}});
        return std::nullopt;
    }
    /// 外置开 / 外置关 — toggle external mode for this group (admin/master only).
    std::string handleExternalToggle(Locale loc, const Message& msg, bool on) {
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "group.private");
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        setGroupSetting(msg, "externalMode", on ? "1" : "0");
        return i18n_.tr(loc, on ? "gate.external_on" : "gate.external_off");
    }
    /// 群管词条 (原版 .group +/-词条) → 内部设定。
    std::string handleGroupTerm(Locale loc, const Message& msg, const std::string& term, bool on) {
        if (const auto it = groupTerms().find(term); it != groupTerms().end()) {
            const auto& [key, trust] = it->second;
            if (!isMaster(msg) && senderTrust(msg) < trust) return i18n_.tr(loc, "group.term_denied", {{"term", term}});
            if (key == "groupLicense") writeLicense(msg, on ? "granted" : "");
            else setGroupSetting(msg, key, on ? "1" : "0");
            if (key == "externalMode") return i18n_.tr(loc, on ? "gate.external_on" : "gate.external_off");
            return i18n_.tr(loc, on ? "group.term_set" : "group.term_cleared", {{"term", term}});
        }
        // 禁用<cmd>: jrrp/draw/me/help/deck/send/ob
        static const std::string kBan = "\xe7\xa6\x81\xe7\x94\xa8";           // 禁用
        if (term.rfind(kBan, 0) == 0) {
            std::string cmd = toLower(trim(term.substr(kBan.size())));
            static const std::set<std::string> kKnown = {"jrrp", "draw", "me", "help", "deck", "send", "ob"};
            if (kKnown.count(cmd)) {
                setGroupCmdDisabled(msg, cmd, on);
                return i18n_.tr(loc, on ? "group.term_set" : "group.term_cleared", {{"term", term}});
            }
        }
        return i18n_.tr(loc, "group.term_unknown", {{"term", term}});
    }
    /// Clear only this account's configuration. Empty overrides mask legacy
    /// defaults without deleting settings still inherited by another account.
    bool clearGroupSettings(const Message& msg) {
        auto* st = db_.getStorage(); if (!st) return false;
        try {
            namespace orm = sqlite_orm;
            auto preserve = [](const std::string& key) {
                return key.rfind("__", 0) == 0 || key == "name" || key == "inviter"
                    || key == "left" || key == "leaving" || key == "locked"
                    || key == "activeLog" || key == "activeLogName" || key == "lastLogOffMsgId"
                    || key.rfind("logTimerStart:", 0) == 0 || key.rfind("logTimerTotal:", 0) == 0
                    || key.rfind("logTimerLastEnd:", 0) == 0;
            };
            st->transaction([&] {
                const auto legacy = st->get_all<GroupSettingRow>(orm::where(
                    orm::c(&GroupSettingRow::platform) == msg.platform and
                    orm::c(&GroupSettingRow::groupId) == msg.targetId));
                if (msg.adapterId.empty()) {
                    for (const auto& row : legacy) if (!preserve(row.key)) st->remove<GroupSettingRow>(row.id);
                } else {
                    std::set<std::string> overridden;
                    auto scoped = st->get_all<GroupAccountSettingRow>(orm::where(
                        orm::c(&GroupAccountSettingRow::adapterId) == msg.adapterId and
                        orm::c(&GroupAccountSettingRow::groupId) == msg.targetId));
                    for (auto row : scoped) {
                        overridden.insert(row.key);
                        if (!preserve(row.key)) { row.value.clear(); st->update(row); }
                    }
                    for (const auto& row : legacy) if (!preserve(row.key) && !overridden.count(row.key)) {
                        GroupAccountSettingRow blank;
                        blank.adapterId = msg.adapterId; blank.platform = msg.platform;
                        blank.groupId = msg.targetId;
                        blank.endpointId = msg.extra.is_object()
                            ? msg.extra.value("__identity_native_target", msg.targetId) : msg.targetId;
                        blank.key = row.key; blank.value = ""; st->insert(blank);
                    }
                }
                return true;
            });
            if (isLogRecording(msg) && timerEnabled(msg)) timerStart(msg, activeLogId(msg));
            return true;
        } catch (const std::exception& e) {
            DICE_LOG_ERROR("Failed to clear group settings: {}", e.what());
            return false;
        }
    }

    std::map<std::string, std::string> groupCommandTargets(const Message& msg) const {
        std::map<std::string, std::string> targets;
        auto* st = db_.getStorage(); if (!st) return targets;
        namespace orm = sqlite_orm;
        std::set<std::string> accountKnownGroups;
        if (!msg.adapterId.empty())
            for (const auto& row : st->get_all<GroupAccountSettingRow>(orm::where(
                     orm::c(&GroupAccountSettingRow::platform) == msg.platform))) {
                accountKnownGroups.insert(row.groupId);
                if (row.adapterId == msg.adapterId)
                    targets[row.groupId] = row.endpointId.empty() ? row.groupId : row.endpointId;
            }
        // Legacy-only groups have no account owner yet. Once account-scoped
        // presence exists, shared metadata must not invent membership for another bot.
        for (const auto& row : st->get_all<GroupSettingRow>(orm::where(
                 orm::c(&GroupSettingRow::platform) == msg.platform)))
            if (!accountKnownGroups.count(row.groupId)) targets.emplace(row.groupId, row.groupId);
        return targets;
    }
    static bool knownGroupTerm(const std::string& term) {
        static const std::set<std::string> known = {
            "禁用jrrp", "禁用draw", "禁用me", "禁用help", "禁用deck", "禁用send", "禁用ob"
        };
        const auto lower = toLower(term);
        return known.count(lower) != 0 || groupTerms().count(lower) != 0;
    }
    #include "group_moderation_commands.inc"



    /// Configured command prefixes (from config dice.command_prefixes), with a
    /// sensible default. Read per message so edits hot-reload.
    std::vector<std::string> commandPrefixes() const {
        try {
            json all = cfg_.getAll();
            if (all.contains("dice") && all["dice"].contains("command_prefixes") &&
                all["dice"]["command_prefixes"].is_array()) {
                std::vector<std::string> v;
                for (const auto& e : all["dice"]["command_prefixes"])
                    if (e.is_string() && !e.get<std::string>().empty())
                        v.push_back(e.get<std::string>());
                if (!v.empty()) return v;
            }
        } catch (...) {}
        // Default: . 。 ! ！ /
        return {".", "\xe3\x80\x82", "!", "\xef\xbc\x81", "/"};
    }

    // ─── Master & cross-target messaging (.send) ─────────────

    /// A bot owner ("Master"). Scoped per platform (so the same id on different
    /// platforms is distinct) and optionally per adapter account — QQ 官方机器人的
    /// OpenID 是每个 AppID 独立的，同一人在不同官机下的 OpenID 不同，因此骰主
    /// 需要能精确到「平台+适配器账号+ID」。adapterId 为空 = 该平台全部账号生效；
    /// platform 为空 = 旧版任意平台条目（保留兼容）。
    struct MasterEntry { std::string platform; std::string adapterId; std::string id; };

    /// Masters from config dice.masters (read per call → hot-reload). Accepts both
    /// new objects {platform,id} and legacy bare-id strings.
    std::vector<MasterEntry> masters() const {
        std::vector<MasterEntry> v;
        try {
            json all = cfg_.getAll();
            if (all.contains("dice") && all["dice"].contains("masters") &&
                all["dice"]["masters"].is_array()) {
                for (const auto& m : all["dice"]["masters"]) {
                    if (m.is_string()) {
                        std::string s = m.get<std::string>();
                        if (!s.empty()) v.push_back({"", "", s});
                    } else if (m.is_object()) {
                        MasterEntry e{m.value("platform", std::string()),
                                      m.value("adapter_id", m.value("adapterId", std::string())),
                                      m.value("id", std::string())};
                        if (!e.id.empty()) v.push_back(e);
                    }
                }
            }
        } catch (...) {}
        return v;
    }
    /// Resolve a configured delivery endpoint to the public identity created by
    /// .bind.  Ambiguous/unbound endpoints deliberately stay distinct: equal
    /// numbers on unrelated platforms must never be collapsed by guesswork.
    std::string canonicalMasterId(const MasterEntry& master) const {
        using identity::BindingStore;
        if ((master.platform.empty() || master.platform == "onebot_v11" || master.platform == "milky") &&
            BindingStore::isRealQQ(master.id)) return master.id;
        if (master.platform.empty()) return {};
        auto* st = db_.getStorage(); if (!st) return {};
        try {
            auto endpoints = st->get_all<IdentityEndpointRow>(orm::where(
                orm::c(&IdentityEndpointRow::adapterType) == master.platform and
                orm::c(&IdentityEndpointRow::kind) == std::string("user") and
                orm::c(&IdentityEndpointRow::endpointId) == master.id));
            std::set<std::string> publicIds;
            for (const auto& endpoint : endpoints) {
                auto identity = st->get<IdentityRow>(endpoint.identityId);
                if (BindingStore::isRealQQ(identity.publicId)) publicIds.insert(identity.publicId);
            }
            if (publicIds.size() == 1) return *publicIds.begin();
        } catch (...) {}
        return {};
    }
    AdapterPtr connectedMasterAdapter(const master_delivery::Recipient& recipient) const {
        if (!recipient.adapterId.empty()) {
            auto adapter = adapters_.getAdapter(recipient.adapterId);
            if (adapter && adapter->isConnected() &&
                (recipient.platform.empty() || adapter->platform() == recipient.platform)) return adapter;
        }
        if (!recipient.platform.empty()) {
            for (auto& adapter : adapters_.allAdapters())
                if (adapter->isConnected() && adapter->platform() == recipient.platform) return adapter;
        } else if (!recipient.canonicalId.empty()) {
            for (auto& adapter : adapters_.allAdapters())
                if (adapter->isConnected() && (adapter->platform() == "onebot_v11" || adapter->platform() == "milky")) return adapter;
        }
        return {};
    }
    /// 精确到账号：adapterId 非空时，账号级条目与平台级条目都命中；
    /// adapterId 为空时仅平台级/任意平台条目命中（保留旧调用语义）。
    bool isMaster(const std::string& platform, const std::string& id,
                  const std::string& adapterId = std::string()) const {
        for (const auto& m : masters())
            if (m.id == id && (m.platform.empty() || m.platform == platform) &&
                (m.adapterId.empty() || m.adapterId == adapterId)) return true;
        return false;
    }
    /// 跨平台骰主继承开关（dice/master_inherit，默认开）。
    bool masterInheritEnabled() const {
        try { return cfg_.get<bool>("dice/master_inherit", true); } catch (...) { return true; }
    }
    /// 该 ID 是否出现在任一平台/任一账号的骰主列表中（用于绑定身份继承）。
    bool isMasterAnyPlatform(const std::string& id) const {
        for (const auto& m : masters()) if (m.id == id) return true;
        return false;
    }
    /// 官方 OpenID 已绑定真实 QQ，且该 QQ 在任一平台/账号的骰主列表中 →
    /// 自动视为当前官机的骰主。绑定流程本身受 .bind/直绑开关约束，
    /// 未绑定的虚拟号不会触发继承。
    bool inheritedOfficialMaster(const std::string& openId, const std::string& botId) const {
        if (openId.empty()) return false;
        std::string publicId;
        try {
            if (botId.empty()) {
                auto* st = db_.getStorage(); if (!st) return false;
                auto eps = st->get_all<IdentityEndpointRow>(orm::where(
                    orm::c(&IdentityEndpointRow::adapterType) == std::string("qq_official") and
                    orm::c(&IdentityEndpointRow::kind) == std::string("user") and
                    orm::c(&IdentityEndpointRow::endpointId) == openId), orm::limit(1));
                if (eps.empty()) return false;
                publicId = st->get<IdentityRow>(eps.front().identityId).publicId;
            } else {
                publicId = identity::BindingStore::instance().publicForOfficial(
                    db_, botId, openId, identity::Kind::User);
            }
        } catch (...) { return false; }
        if (!identity::BindingStore::isRealQQ(publicId)) return false;
        return isMasterAnyPlatform(publicId);
    }
    // 消息重载：先做别名归并（原版 TinyList 在 master 判断之前生效），别名号享主号身份。
    bool isMaster(const Message& msg) const {
        if (actsAsBot(msg)) return true;
        // QQ 官方机器人：OpenID 是每个 AppID 独立的账号标识，先按「平台+账号+OpenID」
        // 精确匹配；再尝试「绑定真实身份跨平台继承」（其他平台是骰主的已绑定用户
        // 自动成为当前官机骰主）；仍未命中时群聊不退回公共号判定（官方群内不可信），
        // 私聊退回别名归并。
        if (msg.platform == "qq_official") {
            // 合成消息（测试台、定时任务等）可能没有 extra；null 上调用 value() 会抛异常。
            const bool hasExtra = msg.extra.is_object();
            const std::string native = hasExtra ? msg.extra.value("__identity_native_sender", std::string()) : std::string();
            const std::string bot = hasExtra ? msg.extra.value("official_bot_id", std::string()) : std::string();
            if (!native.empty() && isMaster("qq_official", native, msg.adapterId)) return true;
            if (!native.empty() && masterInheritEnabled() && inheritedOfficialMaster(native, bot)) return true;
            if (msg.type == MessageType::kGroup) return false;
            return isMaster("qq_official", resolveAlias("qq_official", msg.senderId), msg.adapterId);
        }
        return isMaster(msg.platform, resolveAlias(msg.platform, msg.senderId), msg.adapterId);
    }

    // ─── Master commands: boton/botoff + black/white lists ───
    // targetType: 0=user, 1=group.  listType: 0=blacklist, 1=whitelist.

    bool banlistHas(int type, int list, const std::string& id) const {
        auto* st = db_.getStorage(); if (!st) return false;
        try {
            namespace orm = sqlite_orm;
            return st->count<BanlistRow>(orm::where(
                orm::c(&BanlistRow::targetType) == type and
                orm::c(&BanlistRow::listType) == list and
                orm::c(&BanlistRow::targetId) == id)) > 0;
        } catch (...) { return false; }
    }
    void banlistAdd(int type, int list, const std::string& id, const std::string& reason) {
        auto* st = db_.getStorage(); if (!st || banlistHas(type, list, id)) return;
        try { BanlistRow r; r.targetType = type; r.listType = list; r.targetId = id;
              r.reason = reason; r.createdAt = nowIso(); st->insert(r); } catch (...) {}
    }
    bool banlistRemove(int type, int list, const std::string& id) {
        auto* st = db_.getStorage(); if (!st) return false;
        bool had = banlistHas(type, list, id);
        try {
            namespace orm = sqlite_orm;
            st->remove_all<BanlistRow>(orm::where(
                orm::c(&BanlistRow::targetType) == type and
                orm::c(&BanlistRow::listType) == list and
                orm::c(&BanlistRow::targetId) == id));
        } catch (...) {}
        return had;
    }
    bool whitelistOnly() const {
        try {
            json all = cfg_.getAll();
            if (all.contains("dice") && all["dice"].contains("whitelist_only"))
                return all["dice"]["whitelist_only"].get<bool>();
        } catch (...) {}
        return false;
    }

public:
    /// Write a group_settings value for an ARBITRARY group (boton/botoff <群号>)。
    /// public：main.cpp 事件层也用它记录群邀请人等。
    void setGroupSettingFor(const std::string& platform, const std::string& groupId,
                            const std::string& key, const std::string& value,
                            const std::string& adapterId = {}, const std::string& endpointId = {}) {
        if (!adapterId.empty()) {
            Message m; m.platform = platform; m.targetId = groupId; m.adapterId = adapterId;
            m.type = MessageType::kGroup;
            // Synthesized remote-control messages have null extra by default.
            // setGroupSetting reads the native endpoint via json::value; without
            // an object the first write throws and used to be silently discarded.
            m.extra = nlohmann::json::object();
            if (!endpointId.empty()) m.extra["__identity_native_target"] = endpointId;
            setGroupSetting(m, key, value);
            return;
        }
        auto* st = db_.getStorage(); if (!st) return;
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<GroupSettingRow>(orm::where(
                orm::c(&GroupSettingRow::platform) == platform and
                orm::c(&GroupSettingRow::groupId) == groupId and
                orm::c(&GroupSettingRow::key) == key));
            if (rows.empty()) { GroupSettingRow r; r.platform = platform; r.groupId = groupId;
                                r.key = key; r.value = value; st->insert(r); }
            else { auto r = rows.front(); r.value = value; st->update(r); }
        } catch (...) {}
    }
    /// Read a group_settings value for an arbitrary group (public：main.cpp AI 分群开关用)。
    std::string getGroupSettingFor(const std::string& platform, const std::string& groupId,
                                   const std::string& key, const std::string& adapterId = {}) const {
        Message m; m.platform = platform; m.targetId = groupId; m.adapterId = adapterId;
        m.type = MessageType::kGroup;
        return getGroupSetting(m, key);
    }
    bool groupCleanupProtected(const std::string& platform, const std::string& groupId,
                            const std::string& adapterId = {}) const {
        if (banlistHas(1, 1, groupId)) return true;
        for (const auto* key : {"cleanupExempt", "locked"})
            if (getGroupSettingFor(platform, groupId, key, adapterId) == "1") return true;
        return !getGroupSettingFor(platform, groupId, "activeLog", adapterId).empty();
    }

    bool groupCleanupExempt(const std::string& platform, const std::string& groupId,
                            const std::string& adapterId = {}) const {
        if (groupCleanupProtected(platform, groupId, adapterId)) return true;
        for (const auto* key : {"leaving", "left", "__removed"})
            if (getGroupSettingFor(platform, groupId, key, adapterId) == "1") return true;
        return false;
    }

    int groupCommandIdleDays(const std::string& platform, const std::string& groupId,
                             const std::string& adapterId) const {
        auto* st = db_.getStorage(); if (!st || adapterId.empty()) return 0;
        namespace orm = sqlite_orm;
        const auto rows = st->get_all<GroupAccountSettingRow>(orm::where(
            orm::c(&GroupAccountSettingRow::adapterId) == adapterId and
            orm::c(&GroupAccountSettingRow::platform) == platform and
            orm::c(&GroupAccountSettingRow::groupId) == groupId and
            orm::c(&GroupAccountSettingRow::key) == std::string("lastCommandAt")));
        return rows.empty() ? 0 : auto_cleanup::idleDays(rows.front().value);
    }

    bool groupPunishExempt(const std::string& platform, const std::string& groupId,
                           const std::string& adapterId = {}) const {
        for (const auto* key : {"locked", "banExempt", "protocolInvalid", "免黑", "协议无效"})
            if (getGroupSettingFor(platform, groupId, key, adapterId) == "1") return true;
        return false;
    }

    bool userPunishExempt(const std::string& platform, const std::string& userId,
                          const std::string& selfId) const {
        if (userId.empty() || userId == "0") return true;
        if (isUserWhitelisted(userId)) return true;
        return trustOf(platform, userId, selfId) > 1;
    }

    bool applyUserBlacklist(const std::string& id, const std::string& reason) {
        if (id.empty() || id == "0" || banlistHas(0, 0, id)) return false;
        banlistAdd(0, 0, id, reason);
        notifyListChange(0, 0, id, true, reason);
        if (onMasterBan) onMasterBan("user", id, reason);
        return true;
    }

    void enforceLegacyKickPunish(const BotEvent& observed, legacy_punish::KickSubject subject, const legacy_punish::Flags& flags) {
        using namespace dice::legacy_punish;
        Parties parties;
        parties.groupExempt = groupPunishExempt(observed.platform, observed.groupId, observed.adapterId);
        parties.operatorExempt = userPunishExempt(observed.platform, observed.operatorId, observed.selfId);
        parties.operatorIsDiceBot = isDiceBot(observed.operatorId);
        const std::string inviter = groupSettingValue(observed.platform, observed.groupId, "inviter", observed.adapterId);
        parties.inviterExempt = inviter.empty() || userPunishExempt(observed.platform, inviter, observed.selfId);
        const auto decision = decideKick(observed, subject, flags, parties);
        if (decision.logOnly) {
            if (!allowsAutoBlacklist(observed)) {
                DICE_LOG_INFO("骰娘 {} 被移出群 {}，平台 {} 不自动拉黑操作者或邀请人。",
                    observed.userId, observed.groupId, observed.platform);
            } else {
                DICE_LOG_INFO("群 {} 目击骰娘 {} 被移出，{}，不自动拉黑操作者 {}。", observed.groupId,
                    observed.userId, observed.memberIsRobot.value_or(false) ? "平台机器人" : "无法确认是否为平台机器人",
                    observed.operatorId);
            }
            return;
        }
        if (decision.clearCleanupExempt)
            setGroupSettingFor(observed.platform, observed.groupId, "cleanupExempt", "0", observed.adapterId);
        const std::string reason = subject == KickSubject::OtherDice
            ? "目击其他骰娘被移出群 " + observed.groupId
            : "将骰娘移出群 " + observed.groupId;
        if (decision.banOperator && applyUserBlacklist(observed.operatorId, reason))
            DICE_LOG_INFO("被踢自动拉黑：操作者 {}（群 {}）", observed.operatorId, observed.groupId);
        if (decision.banInviter && applyUserBlacklist(inviter, reason + ";入群邀请者"))
            DICE_LOG_INFO("被踢连带拉黑邀请人：{}（群 {}）", inviter, observed.groupId);
    }

    void enforceLegacyMutePunish(const BotEvent& event, const legacy_punish::Flags& flags) {
        using namespace dice::legacy_punish;
        const bool targetIsSelf = !event.selfId.empty() && event.userId == event.selfId;
        Parties parties;
        parties.groupExempt = groupPunishExempt(event.platform, event.groupId, event.adapterId);
        parties.operatorExempt = userPunishExempt(event.platform, event.operatorId, event.selfId);
        parties.operatorIsDiceBot = isDiceBot(event.operatorId);
        const std::string inviter = groupSettingValue(event.platform, event.groupId, "inviter", event.adapterId);
        parties.inviterExempt = inviter.empty() || userPunishExempt(event.platform, inviter, event.selfId);
        const auto decision = decideMute(event, targetIsSelf, flags, parties);
        if (decision.clearCleanupExempt)
            setGroupSettingFor(event.platform, event.groupId, "cleanupExempt", "0", event.adapterId);
        const std::string reason = "在群 " + event.groupId + " 中禁言骰娘";
        if (decision.banOperator && applyUserBlacklist(event.operatorId, reason))
            DICE_LOG_INFO("被禁言自动拉黑：操作者 {}（群 {}）", event.operatorId, event.groupId);
        if (decision.banInviter && applyUserBlacklist(inviter, reason + ";入群邀请者"))
            DICE_LOG_INFO("被禁言连带拉黑邀请人：{}（群 {}）", inviter, event.groupId);
        if (!decision.leaveGroup) return;
        AdapterPtr adapter;
        if (!event.adapterId.empty()) adapter = adapters_.getAdapter(event.adapterId);
        if (adapter && requestGroupLeave(adapter, event.groupId, "被禁言自动退群", "mute_leave", reason))
            setGroupSettingFor(event.platform, event.groupId, kLeaveRequestedAt, leaveRequestStamp(), event.adapterId);
    }

    void sendGroupFarewellThenLeave(const AdapterPtr& adapter, const std::string& groupId,
                                    const std::string& text, const std::string& cause,
                                    const std::string& operation, const std::string& reason) {
        if (!adapter || groupId.empty()) return;
        if (!text.empty()) adapter->sendGroupMessage(groupId, text);
        auto weak = std::weak_ptr<IAdapter>(adapter);
        drogon::app().getLoop()->runAfter(0.5, [this, weak, groupId, cause, operation, reason]() {
            auto a = weak.lock();
            if (!a || !a->isConnected()) {
                DICE_LOG_INFO("已发送退场消息，但适配器离线，未提交退群（group {}）", groupId);
                return;
            }
            if (!requestGroupLeave(a, groupId, cause, operation, reason)) return;
            setGroupSettingFor(a->platform(), groupId, kLeaveRequestedAt, leaveRequestStamp(), a->id());
        });
    }

    // The record-retention pass never calls a platform API. Keep cards, transcripts,
    // identities, policy and plugin variables; expire only management records.
    std::pair<int, int> cleanupLocalRecords(int userDays, int groupDays) {
        auto* st = db_.getStorage(); if (!st) return {};
        namespace orm = sqlite_orm;
        std::lock_guard lock(groupPresenceMutex());
        int users = 0, groups = 0;
        st->transaction([&] {
            if (userDays > 0) for (const auto& row : st->get_all<PlayerProfileRow>()) {
                if (row.trustLevel > 0 || isMasterUser(row.platform, row.userId)
                    || isUserWhitelisted(row.userId)) continue;
                bool self = false;
                for (const auto& a : adapters_.allAdapters())
                    if (a->platform() == row.platform && a->getLoginId() == row.userId) self = true;
                if (self) continue;
                const auto last = (std::max)({row.lastSeenAt, row.lastCmdAt, row.createdAt});
                if (!auto_cleanup::inactive(last, userDays)) continue;
                st->remove<PlayerProfileRow>(row.id); ++users;
            }
            if (groupDays <= 0) return true;
            using Key = std::tuple<std::string, std::string, std::string>;
            std::map<Key, std::map<std::string, std::string>> records;
            std::set<std::pair<std::string, std::string>> bound;
            for (const auto& row : st->get_all<GroupAccountSettingRow>()) {
                records[{row.platform, row.groupId, row.adapterId}][row.key] = row.value;
                bound.emplace(row.platform, row.groupId);
            }
            for (const auto& row : st->get_all<GroupSettingRow>())
                if (!bound.count({row.platform, row.groupId}))
                    records[{row.platform, row.groupId, ""}][row.key] = row.value;
            for (auto& [key, values] : records) {
                const auto& [platform, gid, aid] = key;
                if (values["__recordExpired"] == "1" || values["__removed"] == "1"
                    || groupCleanupProtected(platform, gid, aid)) continue;
                const auto last = (std::max)(values["lastSeenAt"], values["lastCommandAt"]);
                if (!auto_cleanup::inactive(last, groupDays)) continue;
                // Keep activity needed by the independent leave policy, and every
                // group switch. Remove stale display metadata, then hide the record
                // until a real incoming message recreates it (discovery is not activity).
                for (const auto* field : {"name", "legacyGroupName", "memberCount", "botRole"}) {
                    if (aid.empty()) st->remove_all<GroupSettingRow>(orm::where(
                        orm::c(&GroupSettingRow::platform) == platform and orm::c(&GroupSettingRow::groupId) == gid
                        and orm::c(&GroupSettingRow::key) == std::string(field)));
                    else st->remove_all<GroupAccountSettingRow>(orm::where(
                        orm::c(&GroupAccountSettingRow::adapterId) == aid and orm::c(&GroupAccountSettingRow::groupId) == gid
                        and orm::c(&GroupAccountSettingRow::key) == std::string(field)));
                }
                setGroupSettingFor(platform, gid, "__recordExpired", "1", aid); ++groups;
            }
            return true;
        });
        return {users, groups};
    }

    /// 本群 AI 功能开关（group_settings key "aiEnabled"，缺省=开）。
    bool aiEnabledForGroup(const std::string& platform, const std::string& groupId,
                           const std::string& adapterId = {}) const {
        return getGroupSettingFor(platform, groupId, "aiEnabled", adapterId) != "0";
    }

    /// AI 白名单模式（dice/ai.whitelist）：开启后仅白名单内的群/私聊可用 AI 对话/NPC，
    /// 非白名单群连 .ai on 都开不了（防群管随意打开）。白名单未启用时恒 true。
    bool aiWhitelistOk(const std::string& platform, const std::string& id, bool isGroup) const {
        try {
            auto a = cfg_.get<nlohmann::json>("dice/ai", nlohmann::json::object());
            if (!a.is_object() || !a.contains("whitelist") || !a["whitelist"].is_object()) return true;
            auto& w = a["whitelist"];
            if (!w.value("enabled", false)) return true;
            if (w.contains("list") && w["list"].is_array())
                for (auto& e : w["list"]) {
                    if (!e.is_object() || e.value("id", std::string()) != id) continue;
                    if (e.value("is_group", true) != isGroup) continue;
                    std::string p = e.value("platform", std::string());
                    if (p.empty() || p == platform) return true;
                }
            return false;
        } catch (...) { return true; }
    }

    // .ai on/off/status —— 本群 AI（对话/NPC）开关。开关需群管权限（与 .bot 一致）；仅群聊。
    std::string handleAi(Locale loc, const std::string& args, const Message& msg) {
        if (msg.type != MessageType::kGroup || msg.targetId.empty())
            return i18n_.tr(loc, "ai.group_only");
        std::string a = toLower(trim(args));
        bool on = aiEnabledForGroup(msg.platform, msg.targetId, msg.adapterId);
        const bool wlOk = aiWhitelistOk(msg.platform, msg.targetId, true);
        if (a.empty() || a == "status")
            return i18n_.tr(loc, !wlOk ? "ai.not_whitelisted" : on ? "ai.status_on" : "ai.status_off");
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        if (a == "on" || a == "1") {
            // 白名单模式下非授权群拒绝开启（群管也不行）。
            if (!wlOk) return i18n_.tr(loc, "ai.not_whitelisted");
            if (on) return i18n_.tr(loc, "ai.already_on");
            setGroupSettingFor(msg.platform, msg.targetId, "aiEnabled", "1", msg.adapterId);
            return i18n_.tr(loc, "ai.on");
        }
        if (a == "off" || a == "0") {
            if (!on) return i18n_.tr(loc, "ai.already_off");
            setGroupSettingFor(msg.platform, msg.targetId, "aiEnabled", "0", msg.adapterId);
            return i18n_.tr(loc, "ai.off");
        }
        return i18n_.tr(loc, on ? "ai.status_on" : "ai.status_off");
    }

    // ─── C：用户权限指令（.trust / .admin，移植原版 nTrust 管理）──────────
    // .trust <@/QQ> [level] —— 查看或设置某用户信任等级(0-255)。需管理员(≥4)；只能设
    // 低于自己等级、且目标当前等级也低于自己。对齐原版 DiceEvent.cpp 的 trust 门控。
    std::string handleTrust(Locale loc, const std::string& args, const Message& msg) {
        const int myLv = trustCommandLevel(msg);
        if (myLv < kTrustAdmin) return i18n_.tr(loc, "gate.no_perm");
        std::string at = atTarget(msg), target; std::optional<int> level;
        {
            std::istringstream iss(args); std::string tk; std::vector<std::string> nums;
            while (iss >> tk) if (isAllDigits(tk)) nums.push_back(tk);
            if (!at.empty()) { target = at; if (!nums.empty()) level = parseIntOr(nums.front(), 0); }
            else { if (!nums.empty()) target = nums[0]; if (nums.size() >= 2) level = parseIntOr(nums[1], 0); }
        }
        if (target.empty()) return i18n_.tr(loc, "trust.usage");
        const int cur = trustOf(msg.platform, target, msg.selfId, msg.adapterId);
        std::string name = personNameOf(msg, target);
        if (!level) return i18n_.tr(loc, "trust.query", {{"user", dice::notice::identity(name, target)}, {"level", std::to_string(cur)}});
        int nl = *level;
        if (nl < 0 || nl > 255) return i18n_.tr(loc, "trust.range", {{"level", std::to_string(nl)}});
        if (nl >= myLv) return i18n_.tr(loc, "trust.too_high");          // 不能授予 ≥ 自己
        if (cur >= myLv) return i18n_.tr(loc, "trust.target_higher");    // 不能改等级不低于自己的人
        setTrust(msg.platform, target, nl);
        std::string origin = (msg.type == MessageType::kGroup) ? msg.targetId : msg.senderId;
        dice::notice::notify(cfg_, adapters_, dice::notice::kRoutine,
            "已将" + dice::notice::named(name, target) + "的信任等级从 " + std::to_string(cur) + " 调整为 " + std::to_string(nl) + "。",
            msg.platform, origin, "trust", msg.adapterId);
        return i18n_.tr(loc, "trust.set", {{"user", dice::notice::identity(name, target)}, {"level", std::to_string(nl)}});
    }

    std::optional<std::string> filterSensitiveCommand(Locale loc, const Message& msg,
                                                       const std::string& text) {
        if (msg.fromSelf || isMaster(msg)) return std::nullopt;
        const int trust = senderTrust(msg);
        if (trust >= kTrustAdmin) return std::nullopt;
        const auto match = sensitiveWordMatcher_.searchText(text);
        if (!match.found()) return std::nullopt;

        std::string matched;
        for (const auto& word : match.words) {
            if (!matched.empty()) matched += "|";
            matched += word;
            if (matched.size() > 512) { matched.resize(512); matched += "..."; break; }
        }
        DICE_LOG_WARN("censor: level={} sender={} target={} rules={}",
                      censor::levelName(match.level), msg.senderId, msg.targetId, matched);

        // 原版 WordCensored 事件：插件接管后，由 break 决定是否中止这条指令。
        if (legacyEventHook_) {
            json event = {{"danger", static_cast<int>(match.level)}, {"words", match.words}};
            if (legacyEventHook_("WordCensored", msg, event)) {
                if (!event.contains("break") || !event["break"].is_boolean() || !event["break"].get<bool>()) return std::nullopt;
                markLegacyHandled({});
                return event.contains("msg_reply") && event["msg_reply"].is_string() ? event["msg_reply"].get<std::string>() : std::string();
            }
        }

        const std::string origin = msg.type == MessageType::kGroup ? msg.targetId : msg.senderId;
        dice::notice::notify(cfg_, adapters_, censor::noticeMask(match.level),
            i18n_.tr(loc, "censor.owner_notice", {
                {"user", dice::notice::named(msg.senderName, msg.senderId)},
                {"target", msg.type == MessageType::kGroup ? dice::notice::groupIdentity(groupSettingValue(msg.platform, msg.targetId, "name", msg.adapterId), origin) : "私聊"}, {"level", censor::levelName(match.level)},
                {"count", std::to_string(match.words.size())}
            }), msg.platform, origin, "censor", msg.adapterId);

        if (!censor::blocks(match.level, trust)) return std::nullopt;
        if (shortcutDepth_ > 0) shortcutSuppressPrefix_ = true;
        const char* key = match.level == censor::Level::Caution ? "censor.caution"
                        : match.level == censor::Level::Warning ? "censor.warning"
                        : "censor.danger";
        return i18n_.tr(loc, key, {{"nick", displayName(msg)}});
    }

    std::string handleSensitiveWordAdmin(Locale loc, const std::string& args,
                                         const Message& msg) {
        (void)msg;
        nlohmann::json config = cfg_.get<nlohmann::json>(
            "dice/censor", nlohmann::json{{"enabled", false}, {"words", nlohmann::json::object()}});
        if (!config.is_object()) config = nlohmann::json::object();
        if (!config.contains("words") || !config["words"].is_object())
            config["words"] = nlohmann::json::object();
        auto& words = config["words"];

        const std::string lowered = toLower(trim(args));
        if (lowered.empty() || lowered == "status" || lowered == "list") {
            return i18n_.tr(loc, "censor.status", {
                {"state", i18n_.tr(loc, config.value("enabled", false)
                    ? "censor.state_on" : "censor.state_off")},
                {"count", std::to_string(words.size())}
            });
        }
        if (lowered == "on" || lowered == "off") {
            config["enabled"] = lowered == "on";
            cfg_.set("dice/censor", config);
            if (!cfg_.save()) return i18n_.tr(loc, "censor.save_failed");
            reloadSensitiveWordRules();
            return i18n_.tr(loc, lowered == "on" ? "censor.enabled" : "censor.disabled");
        }

        if (args[0] == '+') {
            const size_t eq = args.find('=');
            if (eq == std::string::npos || eq + 1 >= args.size())
                return i18n_.tr(loc, "censor.admin_usage");
            const auto level = censor::parseLevel(args.substr(1, eq - 1), censor::Level::Warning);
            size_t added = 0, start = eq + 1;
            while (start <= args.size()) {
                const size_t bar = args.find('|', start);
                const std::string word = trim(args.substr(start,
                    bar == std::string::npos ? std::string::npos : bar - start));
                if (censor::validRuleWord(word) && words.size() < 5000) {
                    words[word] = static_cast<int>(level);
                    ++added;
                }
                if (bar == std::string::npos) break;
                start = bar + 1;
            }
            if (!added) return i18n_.tr(loc, "censor.no_valid_words");
            config["enabled"] = true;
            cfg_.set("dice/censor", config);
            if (!cfg_.save()) return i18n_.tr(loc, "censor.save_failed");
            reloadSensitiveWordRules();
            return i18n_.tr(loc, "censor.added", {
                {"count", std::to_string(added)}, {"level", censor::levelName(level)}
            });
        }

        if (args[0] == '-') {
            size_t removed = 0, start = 1;
            while (start <= args.size()) {
                const size_t bar = args.find('|', start);
                const std::string wanted = trim(args.substr(start,
                    bar == std::string::npos ? std::string::npos : bar - start));
                const std::string normalized = censor::normalize(wanted);
                std::vector<std::string> eraseKeys;
                for (const auto& [word, ignored] : words.items()) {
                    (void)ignored;
                    if (!normalized.empty() && censor::normalize(word) == normalized)
                        eraseKeys.push_back(word);
                }
                for (const auto& word : eraseKeys) { words.erase(word); ++removed; }
                if (bar == std::string::npos) break;
                start = bar + 1;
            }
            if (!removed) return i18n_.tr(loc, "censor.none_removed");
            cfg_.set("dice/censor", config);
            if (!cfg_.save()) return i18n_.tr(loc, "censor.save_failed");
            reloadSensitiveWordRules();
            return i18n_.tr(loc, "censor.removed", {{"count", std::to_string(removed)}});
        }
        return i18n_.tr(loc, "censor.admin_usage");
    }

    // .admin add/del/list <@/QQ> —— 授予/撤销管理员(=trust 4) / 列出管理员。需 Master。
    #include "legacy_admin_commands.inc"
    #include "seal_text.inc"

    std::string handleAdmin(Locale loc, const std::string& args, const Message& msg) {
        const bool master = isMaster(msg);
        if (!master && senderTrust(msg) < kTrustAdmin) return i18n_.tr(loc, "gate.not_master");
        std::istringstream iss(args); std::string act; iss >> act;
        const std::string actRaw = act;
        act = toLower(act);
        {
            const auto [word, rest] = splitCommand(trim(args));
            if (auto reply = handleAdminOption(loc, msg, word, rest)) return *reply;
            if (auto reply = tryHandleMaster(loc, msg, trim(args))) return *reply;
        }
        // 授予、撤销权限只归骰主。
        if (!master && (act == "add" || act == "del" || act == "account-alias")) return i18n_.tr(loc, "gate.not_master");
        std::string origin = (msg.type == MessageType::kGroup) ? msg.targetId : msg.senderId;
        if (act == "censor") {
            std::string censorArgs;
            std::getline(iss, censorArgs);
            return handleSensitiveWordAdmin(loc, trim(censorArgs), msg);
        }
        if (act == "account-alias") {
            std::string accountArgs; std::getline(iss, accountArgs);
            return handleAccountAlias(loc, trim(accountArgs), msg);
        }
        if (act == "clock" || (act.size() > 5 && act.rfind("clock", 0) == 0
                               && (act[5] == '+' || act[5] == '-'))) {
            std::string clockArgs = act == "clock" ? std::string() : actRaw.substr(5);
            std::string tail;
            std::getline(iss, tail);
            if (!trim(tail).empty()) clockArgs += (clockArgs.empty() ? "" : " ") + trim(tail);
            return handleLegacyLuaClock(loc, trim(clockArgs), msg);
        }
        if (act == "notice") {
            std::string noticeArgs;
            std::getline(iss, noticeArgs);
            noticeArgs = trim(noticeArgs);
            return handleAdminNotice(loc, msg, noticeArgs);
        }
        if (act == "list") {
            std::string out; auto* st = db_.getStorage();
            if (st) try {
                namespace orm = sqlite_orm;
                auto rows = st->get_all<PlayerProfileRow>(orm::where(
                    orm::c(&PlayerProfileRow::platform) == msg.platform
                        and orm::c(&PlayerProfileRow::trustLevel) >= kTrustAdmin));
                for (const auto& r : rows)
                    out += (out.empty() ? "" : "\n") + dice::notice::identity(personNameOf(msg, r.userId), r.userId);
            } catch (...) { DICE_LOG_EXCEPTION("listing player administrators"); }
            return i18n_.tr(loc, "admin.list", {{"list", out.empty() ? i18n_.tr(loc, "admin.none") : out}});
        }
        std::string target = atTarget(msg);
        if (target.empty()) { std::string tk; while (iss >> tk) if (isAllDigits(tk)) { target = tk; break; } }
        if (target.empty() || (act != "add" && act != "del")) return i18n_.tr(loc, "admin.usage");
        std::string name = personNameOf(msg, target);
        if (act == "add") {
            setTrust(msg.platform, target, kTrustAdmin);
            dice::notice::notify(cfg_, adapters_, dice::notice::kCritical,
                "已授予" + dice::notice::named(name, target) + "骰娘管理权限。",
                msg.platform, origin, "admin", msg.adapterId);
            return i18n_.tr(loc, "admin.added", {{"user", dice::notice::identity(name, target)}});
        }
        if (getTrust(msg.platform, target) < kTrustAdmin) return i18n_.tr(loc, "admin.not_admin");
        setTrust(msg.platform, target, kTrustNormal);
        dice::notice::notify(cfg_, adapters_, dice::notice::kCritical,
            "已收回" + dice::notice::named(name, target) + "的骰娘管理权限。",
            msg.platform, origin, "admin", msg.adapterId);
        return i18n_.tr(loc, "admin.removed", {{"user", dice::notice::identity(name, target)}});
    }

    std::string handleLegacyLuaClock(Locale loc, const std::string& args, const Message& msg) {
        auto* st = db_.getStorage();
        if (!st) return i18n_.tr(loc, "admin.clock_error");
        const auto request = legacy_clock::parse(args);
        const std::string targetType = msg.type == MessageType::kPrivate ? "private" : "group";
        const std::string targetId = msg.type == MessageType::kPrivate ? msg.senderId : msg.targetId;
        auto sameWindow = [&](const ScheduledTaskRow& row) {
            return row.platform == msg.platform && row.targetType == targetType && row.targetId == targetId
                && (row.adapterId.empty() || row.adapterId == msg.adapterId);
        };
        if (request.operation == legacy_clock::Operation::kList) {
            std::string list;
            try {
                for (const auto& row : st->get_all<ScheduledTaskRow>()) {
                    std::string line;
                    if (row.action == "lua") {
                        line = row.content + " " + row.cronTime + " [Lua]";
                    } else if (row.action == "command" && sameWindow(row)) {
                        const std::string when = row.triggerType == "interval"
                            ? "every " + std::to_string(row.intervalMin) + "min"
                            : row.triggerType == "once" ? row.onceDate + " " + row.cronTime : row.cronTime;
                        line = row.name + " " + when + " [" + targetType + ":" + targetId + "] " + row.content;
                    } else continue;
                    if (!row.enabled) line += " [off]";
                    list += (list.empty() ? "" : "\n") + line;
                }
            } catch (...) {}
            return i18n_.tr(loc, "admin.clock_list", {{"list", list.empty()
                ? i18n_.tr(loc, "admin.clock_none") : list}});
        }
        if (request.operation == legacy_clock::Operation::kAdd) {
            const auto normalizedTime = legacy_clock::normalizeDailyTime(request.time);
            if (!normalizedTime) return i18n_.tr(loc, "admin.clock_bad_time");
            const std::string clockTime = *normalizedTime;
            if (!request.command.empty()) {
                if (targetId.empty()) return i18n_.tr(loc, "admin.clock_error");
                try {
                    ScheduledTaskRow row;
                    bool updating = false;
                    for (const auto& existing : st->get_all<ScheduledTaskRow>()) {
                        if (existing.action == "command" && existing.name == request.name && sameWindow(existing)) {
                            row = existing; updating = true; break;
                        }
                    }
                    row.name = request.name;
                    row.adapterId = msg.adapterId;
                    row.platform = msg.platform;
                    row.targetType = targetType;
                    row.targetId = targetId;
                    row.cronTime = clockTime;
                    row.days.clear(); row.content = request.command; row.enabled = 1;
                    row.action = "command"; row.condition.clear(); row.triggerType = "daily";
                    row.intervalMin = 0; row.onceDate.clear();
                    if (!updating) row.createdAt = nowIso();
                    const std::time_t current = std::time(nullptr);
                    const std::string hm = utils::formatTimeInTimezone(current, "%H:%M");
                    row.lastRun = clockTime <= hm
                        ? utils::formatTimeInTimezone(current, "%Y-%m-%d") : std::string();
                    if (updating) st->update(row); else st->insert(row);
                    notifyMasters({"schedule_manage", "定时任务变更", "已" + std::string(updating ? "修改" : "添加") +
                        "定时指令任务「" + request.name + "」，每天服务器时间 " + clockTime + " 执行。\n指令：" + dice::notice::triggerText(request.command), 1}, msg.adapterId);
                    return i18n_.tr(loc, "admin.clock_command_added", {
                        {"task", request.name}, {"time", clockTime}, {"command", request.command}});
                } catch (const std::exception& e) {
                    DICE_LOG_ERROR("failed to save scoped plugin clock '{}': {}", request.name, e.what());
                    return i18n_.tr(loc, "admin.clock_error");
                }
            }
            if (!luaTaskExists_ || !luaTaskExists_(request.name))
                return i18n_.tr(loc, "admin.clock_not_found", {{"task", request.name}});
            try {
                ScheduledTaskRow row;
                bool updating = false;
                for (const auto& existing : st->get_all<ScheduledTaskRow>()) {
                    if (existing.action == "lua" && existing.content == request.name) {
                        row = existing; updating = true; break;
                    }
                }
                row.name = "Lua: " + request.name;
                row.adapterId = msg.adapterId;
                row.platform = msg.platform;
                row.targetType = "private";
                row.targetId = msg.senderId.empty() ? "lua" : msg.senderId;
                row.cronTime = clockTime;
                row.days.clear(); row.content = request.name; row.enabled = 1;
                row.action = "lua"; row.condition.clear(); row.triggerType.clear();
                row.intervalMin = 0; row.onceDate.clear();
                if (!updating) row.createdAt = nowIso();
                const std::time_t current = std::time(nullptr);
                const std::string hm = utils::formatTimeInTimezone(current, "%H:%M");
                row.lastRun = clockTime <= hm
                    ? utils::formatTimeInTimezone(current, "%Y-%m-%d") : std::string();
                if (updating) st->update(row); else st->insert(row);
                notifyMasters({"schedule_manage", "定时任务变更", "已" + std::string(updating ? "修改" : "添加") +
                    "全局 Lua 定时函数「" + request.name + "」，每天服务器时间 " + clockTime + " 执行。", 1}, msg.adapterId);
                return i18n_.tr(loc, "admin.clock_added", {{"task", request.name}, {"time", clockTime}});
            } catch (const std::exception& e) {
                DICE_LOG_ERROR("failed to save legacy Lua clock '{}': {}", request.name, e.what());
                return i18n_.tr(loc, "admin.clock_error");
            }
        }
        if (request.operation == legacy_clock::Operation::kRemove) {
            int removed = 0;
            try {
                const auto rows = st->get_all<ScheduledTaskRow>();
                // A scoped command with the same name shadows a global task in
                // this window; remove it first so one command never deletes both.
                for (const auto& row : rows) {
                    if (row.action == "command" && row.name == request.name && sameWindow(row)) {
                        st->remove<ScheduledTaskRow>(row.id); ++removed;
                    }
                }
                if (!removed) {
                    for (const auto& row : rows) {
                        if (row.action == "lua" && row.content == request.name) {
                            st->remove<ScheduledTaskRow>(row.id); ++removed;
                        }
                    }
                }
            } catch (...) { return i18n_.tr(loc, "admin.clock_error"); }
            if (removed) notifyMasters({"schedule_manage", "定时任务变更", "已删除定时任务「" + request.name + "」，共 " + std::to_string(removed) + " 条。", 1}, msg.adapterId);
            return removed ? i18n_.tr(loc, "admin.clock_removed", {{"task", request.name}})
                           : i18n_.tr(loc, "admin.clock_schedule_not_found", {{"task", request.name}});
        }
        return i18n_.tr(loc, "admin.clock_usage");
    }
    bool updateLegacyNoticeWindow(const std::string& args, const std::string& platform,
                                  const std::string& adapterId) {
        std::istringstream in(args);
        std::string kind, chatId, change;
        in >> kind >> chatId >> change;
        kind = toLower(kind);
        const bool isGroup = kind == "group" || kind == "grp";
        const bool isPrivate = kind == "qq" || kind == "user" || kind == "private";
        if ((!isGroup && !isPrivate) || chatId.empty() || change.size() < 2 ||
            (change[0] != '+' && change[0] != '-') || !isAllDigits(change.substr(1))) return false;
        const int mask = parseIntOr(change.substr(1), 0);
        if (mask <= 0 || mask > 0xFFFF) return false;
        try {
            using J = nlohmann::json;
            J nc = cfg_.get<J>("dice/notice", J::object());
            if (!nc.is_object()) nc = J::object();
            J wins = nc.contains("windows") && nc["windows"].is_array()
                ? nc["windows"] : J::array();
            int idx = -1, globalFallback = -1;
            for (int i = 0; i < static_cast<int>(wins.size()); ++i) {
                if (!wins[i].is_object() ||
                    wins[i].value("platform", std::string()) != platform ||
                    wins[i].value("chat_id", std::string()) != chatId ||
                    wins[i].value("is_group", true) != isGroup) continue;
                const std::string rowAdapter = wins[i].value("adapter_id", std::string());
                if (rowAdapter == adapterId) { idx = i; break; }
                if (rowAdapter.empty()) globalFallback = i;
            }
            if (idx < 0) idx = globalFallback;
            if (change[0] == '+') {
                const int combined = (idx >= 0 ? wins[idx].value("level_mask", 0) : 0) | mask;
                if (idx < 0) {
                    wins.push_back(J{{"platform", platform}, {"adapter_id", adapterId},
                        {"chat_id", chatId}, {"is_group", isGroup},
                        {"level_mask", combined}, {"events", J::array()}});
                } else wins[idx]["level_mask"] = combined;
            } else if (idx >= 0) {
                const int remaining = wins[idx].value("level_mask", 0) & ~mask;
                if (remaining > 0) wins[idx]["level_mask"] = remaining;
                else wins.erase(wins.begin() + idx);
            }
            nc["windows"] = wins;
            if (!cfg_.setAndSave("dice/notice", nc)) return false;
            auto context = activeProcessingContext;
            context.origin.targetId = chatId; context.origin.targetType = isGroup ? "group" : "user";
            context.origin.targetName.clear(); dice::notice::enrichOrigin(context.origin, adapters_);
            const auto target = isGroup ? dice::notice::groupIdentity(context.origin.targetName, chatId)
                : dice::notice::named(context.origin.targetName, chatId);
            ProcessingScope scope(std::move(context));
            dice::notice::emitSafely(cfg_, adapters_, {"notice_manage", "通知订阅变更", "已调整" + target +
                "的通知订阅，" + std::string(change[0] == '+' ? "增加" : "移除") + dice::notice::levelNames(mask) + "级通知。", 1}, adapterId);
            return true;
        } catch (const std::exception& e) {
            DICE_LOG_ERROR("failed to update legacy Lua notice window: {}", e.what());
            return false;
        }
    }

    bool sendLegacyNotice(const std::string& args, const std::string& adapterId) {
        auto [maskText, text] = splitCommand(args);
        if (!isAllDigits(maskText) || trim(text).empty()) return false;
        const int mask = parseIntOr(maskText, 0);
        if (mask <= 0 || mask > 0xFFFF) return false;
        dice::notice::notify(cfg_, adapters_, mask, trim(text), "", "", "", adapterId);
        return true;
    }
    // Original Dice! `.user` compatibility backed by DiceNext's unified
    // profile and banlist. Irreversible record/card deletion remains a WebUI
    // operation so an accidental chat command cannot erase user data.
    std::string userState(Locale loc, const Message& msg) const {
        PlayerProfileRow row;
        row.platform = msg.platform; row.userId = msg.senderId; row.nickname = msg.senderName;
        if (auto* st = db_.getStorage()) try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<PlayerProfileRow>(orm::where(
                orm::c(&PlayerProfileRow::platform) == msg.platform and
                orm::c(&PlayerProfileRow::userId) == msg.senderId), orm::limit(1));
            if (!rows.empty()) row = rows.front();
        } catch (...) {}
        return i18n_.tr(loc, "legacy_user.state", {
            {"user", row.nickname.empty() ? msg.senderId : row.nickname + "(" + msg.senderId + ")"},
            {"trust", std::to_string(trustOf(msg))},
            {"created", row.createdAt.empty() ? "-" : row.createdAt},
            {"commands", std::to_string(row.cmdCount)},
            {"cards", std::to_string(cards_.listCards(msg.senderId).size())},
            {"last", row.lastCmdAt.empty() ? "-" : row.lastCmdAt}
        });
    }
    std::string handleLegacyUser(Locale loc, const std::string& args, const Message& msg) {
        auto [actionRaw, rest] = splitCommand(trim(args));
        const std::string action = toLower(actionRaw);
        if (action == "state") {
            Message who = msg;   // 管理员可以查看其他用户
            if (auto target = atTarget(msg); !target.empty() || isAllDigits(rest)) {
                if (target.empty()) target = rest;
                if (target != msg.senderId && trustOf(msg) < kTrustAdmin) return i18n_.tr(loc, "gate.not_admin");
                if (target != msg.senderId) who = playerView(msg, target);
            }
            return userState(loc, who);
        }
        if (action == "trust") return handleTrust(loc, rest.empty() && atTarget(msg).empty() ? msg.senderId : rest, msg);

        if (action == "tojson") {
            std::string target = atTarget(msg);
            if (target.empty()) {
                std::istringstream iss(rest); std::string token;
                while (iss >> token) if (isAllDigits(token)) { target = token; break; }
            }
            if (target.empty()) target = msg.senderId;
            if (target != msg.senderId && trustOf(msg) < kTrustAdmin)
                return i18n_.tr(loc, "gate.not_admin");
            auto* st = db_.getStorage();
            if (!st) return i18n_.tr(loc, "legacy_user.not_found", {{"user", target}});
            try {
                namespace orm = sqlite_orm;
                auto rows = st->get_all<PlayerProfileRow>(orm::where(
                    orm::c(&PlayerProfileRow::platform) == msg.platform and
                    orm::c(&PlayerProfileRow::userId) == target), orm::limit(1));
                if (rows.empty()) return i18n_.tr(loc, "legacy_user.not_found", {{"user", target}});
                const auto& r = rows.front();
                return nlohmann::json{{"platform", r.platform}, {"userId", r.userId},
                    {"nickname", r.nickname}, {"trustLevel", r.trustLevel},
                    {"cmdCount", r.cmdCount}, {"groupCmdCount", r.groupCmdCount},
                    {"favor", r.favor}, {"lastCmdAt", r.lastCmdAt},
                    {"createdAt", r.createdAt}, {"cards", cards_.listCards(target)}}.dump();
            } catch (...) {
                return i18n_.tr(loc, "legacy_user.not_found", {{"user", target}});
            }
        }

        if (action == "diss") {
            const int mine = trustOf(msg);
            if (mine < kTrustAdmin) return i18n_.tr(loc, "gate.not_admin");
            std::string target = atTarget(msg), reason;
            std::istringstream iss(rest); std::string token;
            while (iss >> token) {
                if (target.empty() && isAllDigits(token)) target = token;
                else { if (!reason.empty()) reason += " "; reason += token; }
            }
            if (target.empty()) return i18n_.tr(loc, "legacy_user.diss_usage");
            if (trustOf(msg.platform, target, msg.selfId) >= mine)
                return i18n_.tr(loc, "trust.target_higher");
            const bool fresh = !banlistHas(0, 0, target);
            banlistAdd(0, 0, target, reason.empty() ? "local diss" : reason);
            if (fresh) notifyListChange(0, 0, target, true, reason);
            return i18n_.tr(loc, fresh ? "legacy_user.dissed" : "legacy_user.already_dissed",
                            {{"user", target}});
        }

        if (action == "kill" || action == "clr")
            return i18n_.tr(loc, "legacy_user.destructive_web");
        return i18n_.tr(loc, "legacy_user.usage");
    }

    /// 账号中心授权与云人物卡。`.cloud <子指令>` 与 `.pc cloud <子指令>` 共用同一条
    /// 通道和同一份令牌：授权一次，云卡读写与真实 QQ 核验都随之生效。
    ///
    /// 授权码不得流经回复日志、AI、插件加工、模拟聊天或跑团日志落库，因此结果由
    /// 原适配器私发，不走普通回复。
    std::string cloudAccountCommand(Locale loc, const std::string& args, const Message& msg) {
        if (msg.type != MessageType::kPrivate || msg.fromSelf)
            return i18n_.tr(loc, "cloud_card.private_only");
        auto adapter = adapters_.getAdapter(msg.adapterId);
        if (!adapter || !adapter->isConnected()) return i18n_.tr(loc, "cloud_card.no_adapter");
        const std::string name = trim(args);
        if (name.empty() || toLower(name) == "help") return i18n_.tr(loc, "cloud_card.usage");
        auto* translations = &i18n_;
        const bool queued = cloudCards_.dispatch(msg, name,
            [adapter, msg, loc, translations](cloud_cards::Result res) {
                if (adapter->isConnected()) adapter->sendReply(msg, translations->tr(loc, res.key, res.args));
            });
        return i18n_.tr(loc, queued ? "cloud_card.queued" : "cloud_card.busy");
    }

    /// 原版 .cloud 的 update / black 只能报告状态并把人指向网页，本体从不在聊天里
    /// 执行；这两个子指令已移除，版本号看 .bot，云黑开关在网页「系统设置」。
    /// 该拼法现在整条让给账号中心授权与云人物卡。
    std::string handleLegacyCloud(Locale loc, const std::string& args, const Message& msg) {
        return cloudAccountCommand(loc, trim(args), msg);
    }

    // Original `.strXXX <text|show|reset|NULL>` writes the same override table
    // used by the WebUI. Only audited one-to-one keys are accepted.
    std::optional<std::string> tryHandleLegacyStr(Locale loc, const Message& msg,
                                                   const std::string& cmd) {
        auto [legacyKey, valueRaw] = splitCommand(cmd);
        if (legacyKey.size() < 3 || toLower(legacyKey.substr(0, 3)) != "str") return std::nullopt;
        if (legacyKey.size() == 3 && !valueRaw.empty()) {   // `.str selfName 内容`：键名与指令分开写
            auto [name, value] = splitCommand(valueRaw);
            legacyKey = toLower(name).starts_with("str") ? name : "str" + name;
            valueRaw = value;
            if (auto self = tryHandleSelfText(loc, msg, legacyKey + " " + valueRaw)) return self;
            if (i18n_.tr(loc, name) != name && isMaster(msg)) return editTemplate(loc, name, name, trim(valueRaw));
        }
        std::string mapped, canonical;
        const std::string wanted = toLower(legacyKey);
        for (const auto& [oldKey, newKey] : legacyv2::msgKeyMap()) {
            if (toLower(oldKey) == wanted) { canonical = oldKey; mapped = newKey; break; }
        }
        if (mapped.empty()) {
            if (wanted == "str") return i18n_.tr(loc, "legacy_str.unsupported", {{"key", legacyKey}});
            return std::nullopt;
        }
        if (!isMaster(msg)) return i18n_.tr(loc, "gate.not_master");

        return editTemplate(loc, canonical, mapped, trim(valueRaw));
    }
    /// 查看、恢复或改写一条回复文案。
    std::string editTemplate(Locale loc, const std::string& canonical, const std::string& mapped, const std::string& value) {
        const std::string lower = toLower(value);
        if (value.empty() || lower == "show")
            return i18n_.tr(loc, "legacy_str.show", {{"key", canonical}, {"mapped", mapped},
                                                     {"text", i18n_.tr(loc, mapped)}});
        const bool reset = lower == "reset";
        const std::string normalized = reset || lower == "null" ? std::string()
            : legacyv2::normalizeLegacyTemplate(canonical, value);
        if (!saveTextOverride(loc, mapped, reset ? nullptr : &normalized)) return i18n_.tr(loc, "legacy_str.failed");
        return i18n_.tr(loc, reset ? "legacy_str.reset" : "legacy_str.set", {{"key", canonical}});
    }

    /// B：便捷推送——把一条通知发给订阅了该级别的骰主通知窗口（供事件层/定时任务调用）。
    void notifyMasters(int level, const std::string& msg, const std::string& op = "",
                       const std::string& adapterId = "") {
        dice::notice::emitSafely(cfg_, adapters_, {op, "", msg, level}, adapterId);
    }
    void notifyMasters(const dice::notice::EventText& text, const std::string& adapterId = "") {
        dice::notice::emitSafely(cfg_, adapters_, text, adapterId);
    }
    bool requestGroupLeave(const AdapterPtr& adapter, const std::string& groupId,
                           const std::string& cause, const std::string& operation = "leave",
                           const std::string& reason = "") {
        dice::notice::LeaveIntent intent;
        intent.cause = cause; intent.operation = operation; intent.reason = reason;
        return dice::notice::requestGroupLeave(cfg_, adapters_, adapter, groupId, std::move(intent));
    }
    void notifyListChange(int type, int list, const std::string& id, bool added, const std::string& reason = "") {
        // Old list mutators may swallow database errors. Verify the resulting
        // state rather than announcing a change that was never applied.
        auto* storage = db_.getStorage();
        if (!storage) return;
        try {
            const bool present = storage->count<BanlistRow>(orm::where(
                orm::c(&BanlistRow::targetType) == type && orm::c(&BanlistRow::listType) == list &&
                orm::c(&BanlistRow::targetId) == id)) > 0;
            if (present != added) return;
        } catch (...) { return; }
        auto context = activeProcessingContext;
        context.origin.targetId = id; context.origin.targetType = type == 1 ? "group" : "user";
        context.origin.targetName.clear(); dice::notice::enrichOrigin(context.origin, adapters_);
        const auto name = context.origin.targetName;
        ProcessingScope scope(std::move(context));
        dice::notice::emitSafely(cfg_, adapters_, dice::notice::listChanged(type, list, id, name, added, reason));
    }

    /// .link：消息从 (platform,gid) 应转发到的目标群列表（active 链接；with=双向，
    /// to=home→target，from=target→home）。供 main.cpp 转发钩子调用。
    std::vector<std::string> linkAimsFor(const std::string& platform, const std::string& gid) const {
        std::vector<std::string> v;
        try {
            auto arr = cfg_.get<nlohmann::json>("dice/links", nlohmann::json::array());
            if (arr.is_array()) for (auto& l : arr) {
                if (!l.is_object() || !l.value("active", true)) continue;
                if (!l.value("platform", std::string()).empty() && l.value("platform", std::string()) != platform) continue;
                std::string home = l.value("home", std::string()), target = l.value("target", std::string());
                std::string mode = l.value("mode", std::string("with"));
                if (home == gid && (mode == "with" || mode == "to")) v.push_back(target);
                if (target == gid && (mode == "with" || mode == "from")) v.push_back(home);
            }
        } catch (...) {}
        return v;
    }

    /// .link 转发一条消息到目标群（带来源前缀由调用方拼好）。公开给 main.cpp。
    void linkForward(const Message& origin, const std::string& targetGid, const std::string& text) {
        pushMessage(origin, MessageType::kGroup, targetGid, text);
    }

    // ─── B：.notice —— 把当前聊天注册为「通知窗口」（接收骰主级通知）。仅 Master。────
    // .notice [on|off|status|level <n>]。level 位掩码：1 例行 / 2 重要 / 4 关键（可叠加，7=全部）。
    std::string handleNotice(Locale loc, const std::string& args, const Message& msg) {
        if (!isMaster(msg)) return i18n_.tr(loc, "gate.not_master");
        std::lock_guard noticeLock(dice::notice_rules::configMutex());
        using J = nlohmann::json;
        std::string plat = msg.platform;
        bool isGroup = msg.type == MessageType::kGroup;
        std::string chatId = isGroup ? msg.targetId : msg.senderId;
        J nc = cfg_.get<J>("dice/notice", J::object());
        if (!nc.is_object()) nc = J::object();
        J wins = (nc.contains("windows") && nc["windows"].is_array()) ? nc["windows"] : J::array();
        int idx = -1;
        for (int i = 0; i < (int)wins.size(); ++i)
            if (wins[i].value("platform", std::string()) == plat
                && wins[i].value("chat_id", std::string()) == chatId
                && wins[i].value("is_group", true) == isGroup) {
                const auto account = wins[i].value("adapter_id", std::string());
                if (account == msg.adapterId) { idx = i; break; }
                if (account.empty() && idx < 0) idx = i; // effective legacy/shared window
            }
        std::istringstream iss(args); std::string act; iss >> act; act = toLower(act);
        if (act.empty() || act == "status") {
            if (idx < 0) {
                for(const auto& rule:dice::notice_rules::all(nc))if(rule.value("enabled",true) && dice::notice_rules::sourceMatches(rule,plat,msg.adapterId))
                    for(const auto& ch:rule.value("channels",J::array()))if(ch.value("kind",std::string())=="chat"
                        && ch.value("platform",std::string())==plat && ch.value("chat_id",std::string())==chatId && ch.value("is_group",true)==isGroup)
                        return i18n_.tr(loc,"notice.status",{{"level",std::to_string(rule.value("level_mask",15))}});
                return i18n_.tr(loc, "notice.off_status");
            }
            return i18n_.tr(loc, "notice.status", {{"level", std::to_string(wins[idx].value("level_mask", (int)dice::notice::kAll))}});
        }
        if (act == "off" || act == "0") {
            J remaining = J::array();
            for (const auto& window : wins) {
                const auto account = window.value("adapter_id", std::string());
                const bool matches = window.value("platform", std::string()) == plat
                    && window.value("chat_id", std::string()) == chatId && window.value("is_group", true) == isGroup
                    && (account.empty() || account == msg.adapterId);
                if (!matches) remaining.push_back(window);
            }
            nc["windows"] = remaining;dice::notice_rules::removeChat(nc,plat,msg.adapterId,chatId,isGroup);
            if (!cfg_.setAndSave("dice/notice", nc)) return i18n_.tr(loc, "notice.save_failed");
            dice::notice::emitSafely(cfg_, adapters_, {"notice_manage", "通知订阅变更", "已关闭当前聊天的通知订阅。", 1}, msg.adapterId);
            return i18n_.tr(loc, "notice.removed");
        }
        int mask = dice::notice::kAll;
        if (act == "level") { std::string n; iss >> n; if (isAllDigits(n)) mask = parseIntOr(n, dice::notice::kAll); else return i18n_.tr(loc, "notice.usage"); }
        else if (act == "on" || act == "1") { /* 默认全部级别 */ }
        else if (isAllDigits(act)) mask = parseIntOr(act, dice::notice::kAll);
        else return i18n_.tr(loc, "notice.usage");
        if (mask < 1) mask = 1; if (mask > (int)dice::notice::kAll) mask = dice::notice::kAll;
        // 指令按级别订阅（同原版 .admin notice）：只含原版会推送的事件，网页可再改成逐项勾选。
        J w = {{"platform", plat}, {"adapter_id", msg.adapterId}, {"chat_id", chatId},
               {"is_group", isGroup}, {"level_mask", mask}, {"events", J::array()}};
        if (idx >= 0) { if (wins[idx].contains("name")) w["name"] = wins[idx]["name"]; wins[idx] = w; }
        else wins.push_back(w);
        nc["windows"] = wins;dice::notice_rules::removeChat(nc,plat,msg.adapterId,chatId,isGroup);
        if (!cfg_.setAndSave("dice/notice", nc)) return i18n_.tr(loc, "notice.save_failed");
        dice::notice::emitSafely(cfg_, adapters_, {"notice_manage", "通知订阅变更", "已将当前聊天的通知级别设置为" + dice::notice::levelNames(mask) + "。", 1}, msg.adapterId);
        return i18n_.tr(loc, "notice.set", {{"level", std::to_string(mask)}});
    }

    // Legacy TinyList permission mappings remain intact. They are deliberately
    // separate from verified .bind identity merges and from command shortcuts.
    // .admin account-alias add <别名ID> <主ID> / del <别名ID> / list
    // 别名账号的信任等级/Master 身份一律按主号计算（信任跟人不跟号）。
    std::string handleAccountAlias(Locale loc, const std::string& args, const Message& msg) {
        if (!isMaster(msg)) return i18n_.tr(loc, "gate.not_master");
        using J = nlohmann::json;
        std::istringstream iss(args); std::string act; iss >> act; act = toLower(act);
        J arr = cfg_.get<J>("dice/aliases", J::array());
        if (!arr.is_array()) arr = J::array();
        if (act == "list") {
            std::string out;
            for (auto& a : arr) if (a.is_object())
                out += (out.empty() ? "" : "\n") + a.value("alias", std::string()) + " -> " + a.value("main", std::string());
            return i18n_.tr(loc, "alias.list", {{"list", out.empty() ? i18n_.tr(loc, "admin.none") : out}});
        }
        std::string a1, a2; iss >> a1 >> a2;
        if (act == "add") {
            if (a1.empty() || a2.empty() || a1 == a2) return i18n_.tr(loc, "alias.usage");
            J na = J::array();   // 同名别名覆盖
            for (auto& a : arr) if (a.is_object() && a.value("alias", std::string()) != a1) na.push_back(a);
            na.push_back(J{{"platform", msg.platform}, {"alias", a1}, {"main", a2}});
            cfg_.set<J>("dice/aliases", na); cfg_.save();
            dice::notice::notify(cfg_, adapters_, dice::notice::kRoutine,
                "已绑定帐号别名：" + dice::notice::named(personNameOf(msg, a1), a1) + " -> " +
                    dice::notice::named(personNameOf(msg, a2), a2) + "。",
                msg.platform, msg.type == MessageType::kGroup ? msg.targetId : msg.senderId, "alias", msg.adapterId);
            return i18n_.tr(loc, "alias.added", {{"alias", a1}, {"main", a2}});
        }
        if (act == "del") {
            if (a1.empty()) return i18n_.tr(loc, "alias.usage");
            J na = J::array(); bool found = false;
            for (auto& a : arr) { if (a.is_object() && a.value("alias", std::string()) == a1) { found = true; continue; } na.push_back(a); }
            if (!found) return i18n_.tr(loc, "alias.not_found");
            cfg_.set<J>("dice/aliases", na); cfg_.save();
            dice::notice::notify(cfg_, adapters_, dice::notice::kRoutine,
                "已解除帐号别名" + dice::notice::named(personNameOf(msg, a1), a1) + "的绑定。", msg.platform,
                msg.type == MessageType::kGroup ? msg.targetId : msg.senderId, "alias", msg.adapterId);
            return i18n_.tr(loc, "alias.removed", {{"alias", a1}});
        }
        return i18n_.tr(loc, "alias.usage");
    }
    std::string handleAlias(Locale loc, const std::string& args, const Message& msg) {
        const auto parsed = shortcut::management(args);
        const bool personal = msg.type == MessageType::kPrivate || parsed.personal;
        const std::string source = i18n_.tr(loc, personal ? "shortcut.personal" : "shortcut.group");
        const std::string action = toLower(parsed.action);
        if (action.empty() || action == "help") return i18n_.tr(loc, "shortcut.usage");
        if (!personal && msg.targetId.empty()) return i18n_.tr(loc, "shortcut.usage");
        if (action == "show" || action == "list") {
            std::string lines;
            try {
                auto append = [&](bool own) {
                    for (const auto& [name, target] : shortcut::list(db_, msg, own)) {
                        if (!lines.empty()) lines += "\n";
                        lines += i18n_.tr(loc, "shortcut.list_item", {{"source", i18n_.tr(loc, own ? "shortcut.personal" : "shortcut.group")},
                            {"shortcut", name}, {"command", target}});
                    }
                };
                if (msg.type != MessageType::kPrivate) append(false);
                append(true);
            } catch (...) { return i18n_.tr(loc, "shortcut.storage_error"); }
            return i18n_.tr(loc, lines.empty() ? "shortcut.list_empty" : "shortcut.list", {{"list", lines}});
        }
        const bool remove = action == "del" || action == "rm";
        const std::string name = remove ? parsed.tail : parsed.action;
        if (!shortcut::validName(name)) return i18n_.tr(loc, "shortcut.invalid_name");
        if (!remove) {
            if (!validShortcutTarget(parsed.tail)) return i18n_.tr(loc, "shortcut.invalid_target");
            try { (void)nlohmann::json::array({name, parsed.tail}).dump(); }
            catch (...) { return i18n_.tr(loc, "shortcut.invalid_target"); }
        }
        const auto result = shortcut::write(db_, msg, personal, name,
            remove ? std::nullopt : std::optional<std::string>(parsed.tail));
        const char* key = result == shortcut::WriteResult::Added ? "shortcut.added" :
            result == shortcut::WriteResult::Replaced ? "shortcut.replaced" :
            result == shortcut::WriteResult::Removed ? "shortcut.removed" :
            result == shortcut::WriteResult::Missing ? "shortcut.not_found" :
            result == shortcut::WriteResult::Limit ? "shortcut.limit" : "shortcut.storage_error";
        return i18n_.tr(loc, key, {{"source", source}, {"shortcut", name}, {"command", parsed.tail}});
    }
    bool validShortcutTarget(const std::string& target) const {
        if (!shortcut::validCommand(target)) return false;
        try { (void)nlohmann::json(target).dump(); } catch (...) { return false; }
        auto body = commandBody(target);
        if (!body || body->empty() || shortcut::invocation(*body)) return false;
        // Verification codes must never enter normal logs or plugin hooks via
        // a shortcut; identity binding keeps its dedicated sensitive pipeline.
        return toLower(shortcut::split(*body).first) != "bind";
    }
    std::string handleShortcut(Locale loc, const std::string& args, const Message& msg,
                                std::optional<Locale> forcedLocale, ReplyContext& context) {
        shortcutHandled_ = true;
        if (shortcutDepth_ > 0) return i18n_.tr(loc, "shortcut.recursion");
        auto [name, tail] = shortcut::split(args);
        if (name.empty() || toLower(name) == "help") return i18n_.tr(loc, "shortcut.execute_usage");
        if (!shortcut::validName(name)) return i18n_.tr(loc, "shortcut.invalid_name");
        std::optional<std::string> target;
        bool personal = true;
        try {
            auto find = [&](bool own) {
                const auto values = shortcut::list(db_, msg, own);
                if (auto it = values.find(name); it != values.end()) { target = it->second; personal = own; }
            };
            if (msg.type != MessageType::kPrivate) find(false);
            if (!target) find(true);
        } catch (...) { return i18n_.tr(loc, "shortcut.storage_error"); }
        if (!target) return i18n_.tr(loc, "shortcut.not_found", {{"shortcut", name}});
        const std::string command = *target + (tail.empty() ? "" : " " + tail);
        if (!validShortcutTarget(command)) return i18n_.tr(loc, "shortcut.invalid_target");
        Message expanded = msg; // Caller, adapter, group, trusted identity and real mentions stay unchanged.
        expanded.content = expanded.rawContent = expanded.displayContent = command;
        if (!expanded.extra.is_object()) expanded.extra = nlohmann::json::object();
        // Do not let a plugin read the original .& invocation from stale gateway
        // segments while msg.message contains the expanded target.
        expanded.extra["segments"] = nlohmann::json::array({{{"type", "text"}, {"data", {{"text", command}}}}});
        struct DepthGuard { int& value; explicit DepthGuard(int& n) : value(n) { ++value; } ~DepthGuard() { --value; } } depth(shortcutDepth_);
        auto targetReply = I18n::captureFragment([&] {
            // Preserve the one persona selected for this invocation, but do not
            // force it onto unrelated messages emitted by the target plugin.
            shortcutNextPersona_ = shortcutPersona_;
            std::string reply = dispatchMessage(expanded, forcedLocale, context);
            const std::string body = shortcutPluginBody_;
            if (reply.empty() && pluginFallbackEligible_) {
                std::optional<std::string> result;
                if (shortcutPluginBridge_ && groupFeatureEnabled(expanded, "plugin")) {
                    // Rule-pack command aliases may have rewritten the target.
                    const auto originalBody = commandBody(command);
                    if (originalBody && body != *originalBody) {
                        expanded.content = expanded.rawContent = expanded.displayContent =
                            command.substr(0, command.size() - originalBody->size()) + body;
                        expanded.extra["segments"][0]["data"]["text"] = expanded.content;
                    }
                    result = shortcutPluginBridge_(expanded, body);
                }
                if (!result) reply = i18n_.tr(loc, "shortcut.target_unknown", {{"command", command}});
                else { reply = *result; shortcutPlugin_ = true; s_replyCat = "plugin"; }
            }
            return reply;
        });
        shortcutHandled_ = true;
        if (targetReply.text.empty() || officialCard_ || shortcutSuppressPrefix_) return targetReply.text;
        auto prefix = I18n::captureFragment([&] {
            return i18n_.tr(loc, "shortcut.trigger_prefix", {{"source", i18n_.tr(loc, personal ? "shortcut.personal" : "shortcut.group")},
                {"command", command}, {"shortcut", name}});
        });
        // A plain prefix must not turn player arguments into Markdown, and a
        // Markdown prefix must not reinterpret literal plugin replies as markup.
        if (targetReply.format == ContentFormat::kMarkdown && prefix.format == ContentFormat::kPlainText)
            prefix.text = markdown::escapeLiteral(prefix.text);
        if (prefix.format == ContentFormat::kMarkdown && targetReply.format == ContentFormat::kPlainText)
            targetReply.text = markdown::escapeLiteral(targetReply.text);
        // Cached Markdown-to-plain rendering may trim the final line break.
        // Keep the prefix on its own line in every transport without doubling it.
        if (!prefix.text.empty() && prefix.text.back() != '\n') prefix.text += '\n';
        return prefix.text + targetReply.text;
    }
    ShortcutPluginFn shortcutPluginBridge_;
private:

    // ─── COC7 house rule (.setcoc) — per group/user, key "cocRule" ──
    // Use the common group-setting path for every operation. In particular,
    // messages from a real adapter carry adapterId and therefore store the rule
    // in group_account_settings, with group_settings retained as the legacy
    // fallback. Reading or clearing only the legacy table makes `.setcoc`
    // acknowledge a change that neither `show` nor an actual check can observe.
    int getCocRule(const Message& msg) const {
        const bool revised = coc7rOn(msg);
        const int fallback = revised ? 0 : defaultCocRule();
        if (msg.targetId.empty()) return fallback;
        return parseIntOr(getGroupSetting(msg, revised ? "coc7r:houseRule" : "cocRule"), fallback);
    }
    /// 没有设置过房规的窗口使用的规则（原版 DefaultCOCRoomRule）。
    int defaultCocRule() const {
        const int rule = cfg_.get<int>("dice/default_coc_rule", 0);
        return rule >= 0 && rule <= 7 ? rule : 0;
    }
    void setCocRule(const Message& msg, int rule) {
        setGroupSetting(msg, coc7rOn(msg) ? "coc7r:houseRule" : "cocRule", std::to_string(rule));
    }
    void clearCocRule(const Message& msg) {
        // Keep an explicit rule-0 value in the current scope. Removing an
        // account row would expose a possibly non-zero legacy shared fallback,
        // contradicting the command's "restore the default" result.
        const bool revised = coc7rOn(msg);
        setGroupSetting(msg, revised ? "coc7r:houseRule" : "cocRule", std::to_string(revised ? 0 : defaultCocRule()));
    }

    /// Map a named COC house rule to its numeric id, or -1 if unknown.
    static int namedCocRule(const std::string& name) {
        if (name == "dg" || name == "deltagreen") return 6;  // Delta Green
        return -1;
    }

    std::optional<std::string> tryHandleSetcoc(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(trim(cmd)) == "setcoc7r") return tryHandleSet(loc, msg, "set coc7r");
        if (toLower(cmd).rfind("setcoc", 0) != 0) return std::nullopt;
        std::string rest = trim(cmd.substr(6));
        std::string lr = toLower(rest);
        if (lr == "help" || lr == "list" || lr == "details" || lr == "?") return i18n_.tr(loc, "help.topic.setcoc");
        if (rest.empty() || lr == "show") {
            int r = getCocRule(msg);
            return i18n_.tr(loc, "setcoc.show", {{"rule", std::to_string(r)}});
        }
        // 改动房规需群管权限（原版 DiceEvent.cpp:1699 canRoomHost 门控 .setcoc）。
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        if (lr == "clr" || lr == "clear") {
            selectCocMode(msg);
            clearCocRule(msg);
            return i18n_.tr(loc, "setcoc.cleared");
        }
        // Named rules (SealDice ".setcoc dg" → Delta Green: doubles 11/22…=大成功/
        // 大失败, mapped to house rule 6).
        if (int named = namedCocRule(lr); named >= 0) {
            selectCocMode(msg);
            setCocRule(msg, named);
            return i18n_.tr(loc, "setcoc.set", {{"rule", lr}});
        }
        if (isAllDigits(rest)) {
            int r = parseIntOr(rest, -1);
            if (r < 0 || r > 7) return i18n_.tr(loc, "setcoc.invalid");
            selectCocMode(msg);
            setCocRule(msg, r);
            return i18n_.tr(loc, "setcoc.set", {{"rule", std::to_string(r)}});
        }
        return i18n_.tr(loc, "setcoc.invalid");
    }

    // Compatibility for legacy .master operations already implemented by Next.
    // Keep an explicit allowlist: this is NOT an arbitrary bot-off command runner.
    std::string handleLegacyMaster(Locale loc, const std::string& args, const Message& msg) {
        if (!isMaster(msg)) return i18n_.tr(loc, "gate.not_master");
        auto [word, rest] = splitCommand(trim(args));
        const auto w = toLower(word);
        if (w.empty()) return i18n_.tr(loc, "master.usage");
        if (w == "admin") {
            auto a = trim(rest);
            if (a.empty()) a = "list";
            else if (a.front() == '+' || a.front() == '-')
                a = std::string(a.front() == '+' ? "add " : "del ") + trim(a.substr(1));
            else if (isAllDigits(a)) a = "add " + a;
            return handleAdmin(loc, a, msg);
        }
        if (w == "clock" || w == "notice" || w == "censor" ||
            (w.size() > 5 && w.rfind("clock", 0) == 0 && (w[5] == '+' || w[5] == '-')))
            return handleAdmin(loc, word + " " + rest, msg);
        if (w == "dismiss") return handleDismiss(loc, rest, msg, false, !trim(rest).empty());
        if (auto result = tryHandleMaster(loc, msg, w + " " + rest)) return *result;
        if (w == "boton" || w == "botoff") return i18n_.tr(loc, "master.need_group");
        return i18n_.tr(loc, "master.unsupported");
    }

    /// Master black/white-list & boton/botoff — FAITHFUL to original Dice!:
    ///   blackqq / blackgroup / whitegroup / whiteqq  [-]<id> [id...]   (no id = list)
    ///   blackfriend                                                    (list)
    ///   boton/botoff <群号>
    /// Removal uses a leading '-' (e.g. ".blackqq -12345"); multiple ids allowed.
    std::optional<std::string> tryHandleMaster(Locale loc, const Message& msg, const std::string& cmd) {
        auto [word, args] = splitCommand(cmd);
        std::string w = toLower(word);
        auto isMasterCmd = [](const std::string& x) {
            static const char* cmds[] = {"boton","botoff","blackqq","blackgroup",
                "whitegroup","whiteqq","blackfriend"};
            for (auto* c : cmds) if (x == c) return true;
            return false;
        };
        if (!isMasterCmd(w)) return std::nullopt;
        std::string a = trim(args);

        // boton/botoff：仅「带群号」才是 master 远程开关；裸 .boton/.botoff（无群号）
        // 不属于 master 命令，返回 nullopt 让 tryHandleBot 当作本群 .bot on/off 处理。
        if (w == "boton" || w == "botoff") {
            std::string gid;
            for (char c : a) { if (std::isdigit((unsigned char)c)) gid += c; else if (!gid.empty()) break; }
            if (gid.empty()) return std::nullopt;   // 裸 botoff/boton → 交给 .bot（本群开关）
            if (!isMaster(msg) && senderTrust(msg) < kTrustAdmin) return i18n_.tr(loc, "gate.not_master");
            setGroupSettingFor(msg.platform, gid, "enabled", w == "boton" ? "1" : "0", msg.adapterId);
            notifyMasters({"group_control", "群指令开关变更", "已通过指令 ." + w + (w == "boton" ? "启用" : "停用") +
                dice::notice::groupIdentity(groupSettingValue(msg.platform, gid, "name", msg.adapterId), gid) + "的指令响应。", 2}, msg.adapterId);
            return i18n_.tr(loc, w == "boton" ? "master.boton" : "master.botoff", {{"group", gid}});
        }

        if (!isMaster(msg) && senderTrust(msg) < kTrustAdmin) return i18n_.tr(loc, "gate.not_master");
        if (w == "blackfriend") return listEntries(loc, 0, 0, "master.list_blackqq");

        // black/white list: [-]<id> [id...] ; no id = list
        int type, list; const char* listKey;
        if (w == "blackqq")         { type = 0; list = 0; listKey = "master.list_blackqq"; }
        else if (w == "blackgroup") { type = 1; list = 0; listKey = "master.list_blackgroup"; }
        else if (w == "whitegroup") { type = 1; list = 1; listKey = "master.list_whitegroup"; }
        else /* whiteqq */          { type = 0; list = 1; listKey = "master.list_whiteqq"; }

        bool erase = false;
        if (!a.empty() && a[0] == '-') { erase = true; a = trim(a.substr(1)); }
        else if (!a.empty() && a[0] == '+') { a = trim(a.substr(1)); }

        std::vector<std::string> ids;
        { std::istringstream iss(a); std::string tk; while (iss >> tk) if (isAllDigits(tk)) ids.push_back(tk); }

        if (ids.empty()) return listEntries(loc, type, list, listKey);   // no id → list

        std::string joined;
        int n = 0;
        for (const auto& id : ids) {
            if (erase) { if (banlistRemove(type, list, id)) { ++n; notifyListChange(type, list, id, false); } }
            else {
                bool fresh = !banlistHas(type, list, id);
                banlistAdd(type, list, id, ""); ++n;
                if (fresh) notifyListChange(type, list, id, true);
                // 主人主动拉黑（仅黑名单、仅新增）→ 云黑上报钩子。
                if (fresh && list == 0 && onMasterBan)
                    onMasterBan(type == 0 ? "user" : "group", id, "");
            }
            if (!joined.empty()) joined += "、";
            joined += id;
        }
        const char* okKey = erase ? "master.removed_n"
            : (list == 1 ? "master.white_added_n" : "master.black_added_n");
        return i18n_.tr(loc, okKey, {{"count", std::to_string(n)}, {"list", joined}});
    }

    /// List entries of one (type,list) category, formatted via @p titleKey {list}.
    std::string listEntries(Locale loc, int type, int list, const char* titleKey) {
        auto* st = db_.getStorage();
        std::string out;
        if (st) try {
            namespace orm = sqlite_orm;
            for (auto& r : st->get_all<BanlistRow>(orm::where(
                    orm::c(&BanlistRow::targetType) == type and orm::c(&BanlistRow::listType) == list))) {
                if (!out.empty()) out += "\n";          // 一行一条
                out += r.targetId + (r.reason.empty() ? "" : "(" + r.reason + ")");
            }
        } catch (...) {}
        return i18n_.tr(loc, titleKey, {{"list", out.empty() ? i18n_.tr(loc, "master.list_empty") : out}});
    }

    /// Hidden results belong to the real caller. Never try a different bot or
    /// platform if the original adapter disappeared while processing the roll.
    void sendPrivate(const Message& origin, const std::string& text, const Message& subject) {
        auto a = adapters_.getAdapter(origin.adapterId);
        if (!a) return;
        Message m;
        m.platform = origin.platform.empty() ? a->platform() : origin.platform;
        m.type = MessageType::kPrivate;
        m.targetId = origin.senderId;
        auto format = I18n::capturedFormat();
        const auto preferred = I18n::outboundPreferredOutput() == ContentFormat::kPlainText
            ? ContentFormat::kPlainText : a->preferredReplyFormat(m);
        auto expanded = presentation::expandComponents(finalizeReply(origin, subject, text, format),
            I18n::outboundPresentationStyle(), preferred, m.platform == "qq_official");
        if (expanded.usedMarkdown) format = ContentFormat::kMarkdown;
        m.presentationActions = std::move(expanded.actions);
        m.content = std::move(expanded.text);
        if (format == ContentFormat::kMarkdown && preferred == ContentFormat::kMarkdown)
            a->sendReplyFormatted(m, m.content, format);
        else
            a->sendMessage(m);
    }

    /// Push a message to an arbitrary target via the originating adapter (or any
    /// connected one as fallback). Used by .send and the web group-management API.
    void pushMessage(const Message& origin, MessageType type,
                     const std::string& target, const std::string& text) {
        auto a = adapters_.getAdapter(origin.adapterId);
        if (!a) for (auto& x : adapters_.allAdapters()) { if (x->isConnected()) { a = x; break; } }
        if (!a) return;
        Message m;
        m.platform = origin.platform.empty() ? a->platform() : origin.platform;
        m.type = type;
        m.targetId = target;
        m.content = text;
        a->sendMessage(m);
    }

    std::string handleSend(Locale loc, const std::string& args, const Message& msg) {
        std::string body = trim(args);
        if (body.empty()) return i18n_.tr(loc, "send.empty");

        // 原版 `.send 窗口 内容`：me / this / [qq|u|user] 账号 / g|group 群号，信任 3 以上可用。
        if (const bool master = isMaster(msg); master || senderTrust(msg) > 2) {
            auto [kw, rest] = splitCommand(body);
            std::string kwl = toLower(kw);
            if (master && kwl == "notice") {
                if (!sendLegacyNotice(rest, msg.adapterId))
                    return i18n_.tr(loc, "admin.notice_send_usage");
                auto [maskText, ignored] = splitCommand(rest);
                return i18n_.tr(loc, "send.master_done", {{"target", "notice " + maskText}});
            }
            const bool group = kwl == "group" || kwl == "g";
            const bool user = kwl == "user" || kwl == "u" || kwl == "qq";
            std::string target;
            MessageType type = group ? MessageType::kGroup : MessageType::kPrivate;
            if (group || user) {
                std::tie(target, rest) = splitCommand(rest);
                if ((kwl == "group" || kwl == "user") && rest.empty()) return i18n_.tr(loc, "send.master_usage");
                if (!isAllDigits(target)) target.clear();
            } else if (kwl == "me") {
                target = msg.senderId;
            } else if (kwl == "this") {
                type = msg.type;
                target = msg.type == MessageType::kPrivate ? msg.senderId : msg.targetId;
            } else if (kw.size() >= 5 && isAllDigits(kw)) {
                target = kw;
            }
            if (!target.empty() && !rest.empty()) {
                pushMessage(msg, type, target, rest);
                return i18n_.tr(loc, "send.master_done", {{"target", target}});
            }
        }

        // Otherwise: forward the message to every configured Master (private).
        auto ms = masters();
        if (ms.empty()) return i18n_.tr(loc, "send.no_master");
        std::string header = (msg.type == MessageType::kPrivate)
            ? i18n_.tr(loc, "send.from_private", {{"user", displayName(msg)}, {"uid", msg.senderId}})
            : i18n_.tr(loc, "send.from_group",
                  {{"group", msg.targetId}, {"user", displayName(msg)}, {"uid", msg.senderId}});
        std::string full = header + "\n" + body;
        std::vector<master_delivery::Recipient> recipients;
        recipients.reserve(ms.size());
        for (const auto& master : ms)
            recipients.push_back({master.platform, master.adapterId, master.id, canonicalMasterId(master)});
        for (const auto& group : master_delivery::groupRecipients(recipients)) {
            // One bound person may have both real QQ and OpenID master entries.
            // Pick one live route (OneBot first, QQ Official fallback) and stop.
            const master_delivery::Recipient* selected = nullptr;
            AdapterPtr a;
            for (int priority = 0; priority <= 2 && !a; ++priority) {
                for (const auto& recipient : group) {
                    if (master_delivery::transportPriority(recipient) != priority) continue;
                    if (auto candidate = connectedMasterAdapter(recipient)) {
                        selected = &recipient; a = std::move(candidate); break;
                    }
                }
            }
            // Preserve the old best-effort fallback for an unscoped/offline entry.
            if (!selected) selected = &group.front();
            if (!a) a = adapters_.getAdapter(msg.adapterId);
            if (!a) for (auto& x : adapters_.allAdapters()) if (x->isConnected()) { a = x; break; }
            if (!a) continue;
            Message pm;
            pm.platform = a->platform();
            pm.type = MessageType::kPrivate;
            pm.targetId = selected->id;
            pm.content = full;
            a->sendMessage(pm);
        }
        return i18n_.tr(loc, "send.done");
    }

    // ─── .group 群设定（查询、功能词条与按账号重置）────────

    std::string handleGroup(Locale loc, const std::string& args, const Message& source,
                            const std::optional<std::pair<std::string, std::string>>& resolved = std::nullopt) {
        std::string command = trim(args);
        Message msg = source;
        const auto [head, rest] = splitCommand(command);
        const bool all = !resolved && toLower(head) == "all";
        const bool targeted = resolved.has_value() || isAllDigits(head);
        const auto targetId = resolved ? resolved->first : head;
        if (all || targeted) {
            if (all && !isMaster(source) && senderTrust(source) < 5)
                return i18n_.tr(loc, "gate.no_perm");
            const auto targets = resolved
                ? std::map<std::string, std::string>{{resolved->first, resolved->second}}
                : groupCommandTargets(source);
            if (targeted && !targets.count(targetId))
                return i18n_.tr(loc, "group.not_found", {{"group", targetId}});
            if (all) {
                const auto terms = legacy_args::groupTerms(rest);
                if (!terms) return i18n_.tr(loc, "group.usage");
                for (const auto& term : *terms)
                    if (!knownGroupTerm(term.name)) return i18n_.tr(loc, "group.term_unknown", {{"term", term.name}});
                std::string results;
                for (const auto& [gid, endpoint] : targets) {
                    if (getGroupSettingFor(source.platform, gid, "__removed", source.adapterId) == "1"
                        || getGroupSettingFor(source.platform, gid, "left", source.adapterId) == "1") continue;
                    if (!results.empty()) results += "\n";
                    results += handleGroup(loc, rest, source, std::make_pair(gid, endpoint));
                }
                return results.empty() ? i18n_.tr(loc, "group.empty") : results;
            }
            msg.type = MessageType::kGroup;
            msg.targetId = targetId;
            if (!msg.extra.is_object()) msg.extra = json::object();
            if (source.type == MessageType::kPrivate || source.targetId != targetId) {
                // A role from the sending group is not proof of authority in the target group.
                msg.extra.erase("role");
                msg.atList.clear();
            }
            msg.extra["__identity_native_target"] = targets.at(targetId);
            if (!resolved) command = trim(rest);
        }
        if (msg.type == MessageType::kPrivate || msg.targetId.empty()) return i18n_.tr(loc, "group.private");
        auto targetResult = [&](const std::string& result) {
            return targeted ? i18n_.tr(loc, "group.target_result", {{"group", msg.targetId}, {"result", result}}) : result;
        };
        // 被「忽略」的群只接受骰主或信任 4 以上从别处解除忽略，其他设置不变。
        const bool locked = isGroupLocked(msg)
            && (command != "-忽略" || (!isMaster(msg) && senderTrust(msg) < kTrustAdmin));
        if (targeted && (locked || getGroupSetting(msg, "__removed") == "1"))
            return targetResult(i18n_.tr(loc, "gate.no_perm"));
        // Remote reads/writes check the target group; own-group bare queries stay available.
        const bool remote = targeted && (source.type == MessageType::kPrivate || source.targetId != msg.targetId);
        // QQ Official's local compatibility allowance is not evidence of a
        // sender's role in some other group. Only verified privilege may cross groups.
        const bool roomHost = !(remote && msg.platform == "qq_official" && !msg.fromSelf)
            && senderIsGroupAdmin(msg);
        const bool allowed = isMaster(msg) || senderTrust(msg) > 0 || roomHost;
        const auto lower = toLower(command);
        if (const auto [word, text] = splitCommand(command); isGroupModeration(toLower(word)))
            return targetResult(handleGroupModeration(loc, msg, toLower(word), text));
        const bool query = command.empty() || lower == "state" || lower == "info";
        if ((targeted || !query) && !allowed) return targetResult(i18n_.tr(loc, "gate.no_perm"));
        if (lower == "auto" || lower.rfind("auto ", 0) == 0)
            return targetResult(handleGroupAuto(loc, msg, trim(command.substr(4))));
        if (lower == "clr" || lower == "clear") {
            return targetResult(i18n_.tr(loc, clearGroupSettings(msg) ? "group.cleared" : "group.clear_failed"));
        }
        if (!command.empty() && (command[0] == '+' || command[0] == '-')) {
            const auto terms = legacy_args::groupTerms(command);
            if (!terms) return targetResult(i18n_.tr(loc, "group.usage"));
            for (const auto& term : *terms)
                if (!knownGroupTerm(term.name)) return targetResult(i18n_.tr(loc, "group.term_unknown", {{"term", term.name}}));
            std::string result;
            for (const auto& term : *terms) {
                if (!result.empty()) result += "\n";
                result += handleGroupTerm(loc, msg, term.name, term.on);
            }
            return targetResult(result);
        }
        if (!command.empty() && lower != "state" && lower != "info")
            return targetResult(i18n_.tr(loc, "group.usage"));

        auto a = adapters_.getAdapter(msg.adapterId);

        bool enabled = !isGroupDisabled(msg);
        int logId = activeLogId(msg);
        std::string logName = getGroupSetting(msg, "activeLogName");
        if (logName.empty() && logId > 0) logName = "log" + std::to_string(logId);
        auto obs = getObservers(msg);

        // Group name + bot role + member count from the adapter cache.
        std::string name = a ? a->getGroupName(msg.targetId) : msg.targetId;
        std::string roleRaw = a ? a->getSelfRole(msg.targetId) : "";
        std::string role = i18n_.tr(loc,
            roleRaw == "owner" ? "group.role_owner" :
            roleRaw == "admin" ? "group.role_admin" :
            roleRaw == "member" ? "group.role_member" : "group.role_unknown");
        int memberCount = a ? a->getGroupMemberCount(msg.targetId) : 0;

        // GM = the active log's creator, if a log is running.
        std::string gm = i18n_.tr(loc, "group.none");
        if (logId > 0) {
            if (auto* st = db_.getLogStorage()) {   // game_logs live in logs.db
                try { auto r = st->get<GameLogRow>(logId); if (!r.gmId.empty()) gm = r.gmId; } catch (...) {}
            }
        }

        // Blacklisted members present (best-effort: needs the member-list cache).
        int blk = 0;
        if (a) {
            json members = a->getMembers(msg.targetId);
            if (members.is_array())
                for (const auto& member : members)
                    if (const auto uid = groupMemberId(member); !uid.empty() && banlistHas(0, 0, uid)) ++blk;
        }

        std::string lvl = blacklistQuitLevel(msg.platform, msg.targetId, msg.adapterId);
        std::string lvlLabel = i18n_.tr(loc, lvl == "admin" ? "group.quit_admin" : "group.quit_member");

        return i18n_.tr(loc, "group.info", {
            {"name", name},
            {"group", msg.targetId},
            {"role", role},
            {"status", i18n_.tr(loc, enabled ? "group.enabled" : "group.disabled")},
            {"log", logId > 0 ? logName : i18n_.tr(loc, "group.none")},
            {"players", std::to_string(memberCount)},
            {"gm", gm},
            {"observers", std::to_string(obs.size())},
            {"blacklist", std::to_string(blk)},
            {"quitLevel", lvlLabel}
        });
    }

    // ─── 群自动化：.group auto pass/kick/mute ─────────────
    // pass=加群自动审核（验证消息含关键字/all 全过），kick/mute=按消息关键字踢人/禁言。
    // 需群管配置（handleGroup 已门控）+ 骰子在群内有管理权限才实际生效。
    std::string handleGroupAuto(Locale loc, const Message& msg, const std::string& rest) {
        std::string r = trim(rest), rl = toLower(r);
        // .group auto / .group auto show → 展示当前设置
        if (r.empty() || rl == "show") {
            auto shown = [&](const std::string& v) {
                return v.empty() ? i18n_.tr(loc, "group.auto.off")
                     : (toLower(v) == "all" ? i18n_.tr(loc, "group.auto.all") : v);
            };
            std::string mm = getGroupSetting(msg, "autoMuteMin"); if (mm.empty()) mm = "10";
            return i18n_.tr(loc, "group.auto.show", {
                {"pass", shown(getGroupSetting(msg, "autoPass"))},
                {"kick", shown(getGroupSetting(msg, "autoKick"))},
                {"mute", shown(getGroupSetting(msg, "autoMute"))},
                {"min", mm}});
        }
        // These settings cause the bot to approve, kick or mute other users.
        // An inviter may manage ordinary dice settings, but invitation alone is
        // not proof of a platform moderation role.
        if (!senderHasGroupModerationPrivilege(msg))
            return i18n_.tr(loc, "gate.no_perm");
        // 骰子须在群内有管理权限（否则踢人/禁言/审批都无效）。仅当**明确是普通成员**时
        // 拦下并提示；admin/owner 或角色未缓存("")时放行（未缓存也允许配置，避免冷启动
        // 时真管理员被误挡；若实际无权，踢/禁在 NapCat 端会无害失败）。
        auto a = adapters_.getAdapter(msg.adapterId);
        std::string botRole = a ? a->getSelfRole(msg.targetId) : "";
        if (botRole == "member")
            return i18n_.tr(loc, "group.auto.need_bot_admin");

        size_t sp = r.find(' ');
        std::string sub = toLower(sp == std::string::npos ? r : r.substr(0, sp));
        std::string kw = sp == std::string::npos ? "" : trim(r.substr(sp + 1));

        if (sub == "pass") {
            if (kw.empty()) { setGroupSetting(msg, "autoPass", ""); return i18n_.tr(loc, "group.auto.pass_off"); }
            bool all = (toLower(kw) == "all");
            setGroupSetting(msg, "autoPass", all ? "all" : kw);
            return i18n_.tr(loc, all ? "group.auto.pass_all" : "group.auto.pass_on", {{"kw", kw}});
        }
        if (sub == "kick") {
            if (kw.empty()) { setGroupSetting(msg, "autoKick", ""); return i18n_.tr(loc, "group.auto.kick_off"); }
            setGroupSetting(msg, "autoKick", kw);
            return i18n_.tr(loc, "group.auto.kick_on", {{"kw", kw}});
        }
        if (sub == "mute") {
            if (kw.empty()) { setGroupSetting(msg, "autoMute", ""); return i18n_.tr(loc, "group.auto.mute_off"); }
            // 可选尾部分钟数：.group auto mute 关键字 30
            int minutes = 10;
            size_t sp2 = kw.find_last_of(' ');
            if (sp2 != std::string::npos) {
                std::string tail = trim(kw.substr(sp2 + 1));
                if (!tail.empty() && std::all_of(tail.begin(), tail.end(), [](unsigned char c){ return std::isdigit(c); })) {
                    minutes = atoi(tail.c_str()); if (minutes < 1) minutes = 1;
                    kw = trim(kw.substr(0, sp2));
                }
            }
            if (kw.empty()) return i18n_.tr(loc, "group.auto.usage");
            setGroupSetting(msg, "autoMute", kw);
            setGroupSetting(msg, "autoMuteMin", std::to_string(minutes));
            return i18n_.tr(loc, "group.auto.mute_on", {{"kw", kw}, {"min", std::to_string(minutes)}});
        }
        return i18n_.tr(loc, "group.auto.usage");
    }

public:
    /// 一条群消息命中「自动踢出/禁言」关键字时执行动作，返回 "kick"/"mute" 或空。
    /// 豁免骰主/群管/信任/邀请人/骰娘自身；骰子须有管理权限。由 main.cpp 消息循环调用。
    std::string applyGroupAutoModeration(const Message& msg) {
        if (msg.type != MessageType::kGroup || msg.targetId.empty() || msg.senderId.empty()) return "";
        if (!msg.selfId.empty() && msg.senderId == msg.selfId) return "";
        const std::string action = groupAutoModerationAction(msg);
        if (action.empty()) return "";
        // 命中关键字才核对身份：核对会向平台查询，不能每条群消息都查一次。
        if (isMaster(msg) || senderIsGroupAdmin(msg)) return "";        // 豁免管理/骰主/信任/邀请人/自控
        auto a = adapters_.getAdapter(msg.adapterId);
        if (!a) return "";
        std::string botRole = a->getSelfRole(msg.targetId);
        if (botRole == "member") return "";                             // 明确是普通成员 → 无管理权，不执行
        if (action == "kick") a->setGroupKick(msg.targetId, msg.senderId);
        else {
            int minutes = parseIntOr(groupSettingValue(msg.platform, msg.targetId, "autoMuteMin", msg.adapterId), 10);
            if (minutes < 1) minutes = 10;
            a->setGroupBan(msg.targetId, msg.senderId, minutes * 60);
        }
        return action;
    }
    /// 命中的自动踢出／禁言关键字对应的动作（"kick" / "mute"），没有命中返回空。
    std::string groupAutoModerationAction(const Message& msg) const {
        const std::string& text = !msg.rawContent.empty() ? msg.rawContent
                                : (!msg.displayContent.empty() ? msg.displayContent : msg.content);
        for (const auto& [setting, action] : {std::pair{"autoKick", "kick"}, std::pair{"autoMute", "mute"}}) {
            const auto keyword = groupSettingValue(msg.platform, msg.targetId, setting, msg.adapterId);
            if (!keyword.empty() && text.find(keyword) != std::string::npos) return action;
        }
        return {};
    }
private:

    // ─── .ob 旁观（观战名单，存 group_settings）──────────────

    std::vector<std::string> getObservers(const Message& msg) const {
        std::string v = getGroupSetting(msg, "observers");
        std::vector<std::string> ids;
        if (v.empty()) return ids;
        try {
            json j = json::parse(v);
            if (j.is_array()) for (auto& e : j) if (e.is_string()) ids.push_back(e.get<std::string>());
        } catch (...) {}
        return ids;
    }
    void setObservers(const Message& msg, const std::vector<std::string>& ids) {
        json j = json::array();
        for (auto& s : ids) j.push_back(s);
        setGroupSetting(msg, "observers", j.dump());
    }

    std::string handleObserve(Locale loc, const std::string& args, const Message& msg) {
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "ob.group_only");
        std::string sub = toLower(trim(args));
        const std::string nick = displayName(msg);
        auto ids = getObservers(msg);
        auto it = std::find(ids.begin(), ids.end(), msg.senderId);
        bool present = (it != ids.end());
        const bool obOff = getGroupSetting(msg, "obOff") == "1";

        // 原版对齐（DiceEvent.cpp:3286）：on/off 是「旁观功能开关」（需群管），
        // exit 才是退出旁观；clr 需群管/GM。
        if (sub == "off") {
            if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
            if (obOff) return i18n_.tr(loc, "ob.off_already");
            setGroupSetting(msg, "obOff", "1");
            return i18n_.tr(loc, "ob.off");
        }
        if (sub == "on") {
            if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
            if (!obOff) return i18n_.tr(loc, "ob.on_already");
            setGroupSetting(msg, "obOff", "0");
            return i18n_.tr(loc, "ob.on");
        }
        if (sub == "list") {
            if (ids.empty()) return i18n_.tr(loc, "ob.empty");
            std::string list;
            for (auto& s : ids) { if (!list.empty()) list += "\n"; list += s; }   // 一行一条
            return i18n_.tr(loc, "ob.list", {{"count", std::to_string(ids.size())}, {"list", list}});
        }
        if (sub == "clr" || sub == "clear") {
            if (!senderIsGroupAdmin(msg) && !gameIsGm(msg, msg.senderId)) return i18n_.tr(loc, "gate.no_perm");
            setObservers(msg, {});
            return i18n_.tr(loc, "ob.cleared", {{"nick", nick}});
        }
        if (sub == "exit") {
            if (!present) return i18n_.tr(loc, "ob.not_in", {{"nick", nick}});
            ids.erase(it); setObservers(msg, ids);
            return i18n_.tr(loc, "ob.exit", {{"nick", nick}});
        }
        if (sub != "join") return i18n_.tr(loc, "help.topic.ob");
        // Only an explicit join may change observer membership.
        if (obOff) return i18n_.tr(loc, "ob.disabled");
        if (present) return i18n_.tr(loc, "ob.already", {{"nick", nick}});
        ids.push_back(msg.senderId); setObservers(msg, ids);
        return i18n_.tr(loc, "ob.joined", {{"nick", nick}});
    }

    // ─── .link 跨窗口消息链接（原版 DiceSession linker，DiceEvent.cpp:2521）────
    // .link with/to/from <群号>（with=双向 to=本群→目标 from=目标→本群）/ start / close /
    // list / state。需信任≥3。链接存 config dice/links；转发由 main.cpp 调 linkAimsFor。
    std::string handleLink(Locale loc, const std::string& args, const Message& msg) {
        if (trustOf(msg) < 3) return i18n_.tr(loc, "gate.no_perm");
        using J = nlohmann::json;
        std::istringstream iss(args); std::string act, target; iss >> act >> target; act = toLower(act);
        J arr = cfg_.get<J>("dice/links", J::array());
        if (!arr.is_array()) arr = J::array();
        auto save = [&]() { cfg_.set<J>("dice/links", arr); cfg_.save(); };
        auto modeText = [&](const std::string& m) {
            return i18n_.tr(loc, m == "with" ? "link.mode_with" : m == "to" ? "link.mode_to" : "link.mode_from");
        };
        if (act == "list") {
            std::string out;
            for (auto& l : arr) if (l.is_object())
                out += (out.empty() ? "" : "\n") + l.value("home", std::string()) + " " + modeText(l.value("mode", std::string("with")))
                     + " " + l.value("target", std::string()) + (l.value("active", true) ? "" : i18n_.tr(loc, "link.suspended"));
            return i18n_.tr(loc, "link.list", {{"list", out.empty() ? i18n_.tr(loc, "link.none") : out}});
        }
        if (msg.type != MessageType::kGroup || msg.targetId.empty()) return i18n_.tr(loc, "link.group_only");
        const std::string home = msg.targetId;
        if (act == "state") {
            std::string out;
            for (auto& l : arr) if (l.is_object() && (l.value("home", std::string()) == home || l.value("target", std::string()) == home))
                out += (out.empty() ? "" : "\n") + l.value("home", std::string()) + " " + modeText(l.value("mode", std::string("with")))
                     + " " + l.value("target", std::string()) + (l.value("active", true) ? "" : i18n_.tr(loc, "link.suspended"));
            return out.empty() ? i18n_.tr(loc, "link.state_none") : i18n_.tr(loc, "link.state", {{"list", out}});
        }
        if (act == "close" || act == "start") {
            bool on = (act == "start"); int n = 0;
            for (auto& l : arr) if (l.is_object() && (l.value("home", std::string()) == home || l.value("target", std::string()) == home)) {
                l["active"] = on; ++n;
            }
            if (n == 0) return i18n_.tr(loc, "link.state_none");
            save();
            return i18n_.tr(loc, on ? "link.started" : "link.closed");
        }
        if (act == "with" || act == "to" || act == "from") {
            if (target.empty() || !isAllDigits(target)) return i18n_.tr(loc, "link.usage");
            if (target == home) return i18n_.tr(loc, "link.self");
            J na = J::array();   // 同 home+target 组合覆盖旧配置
            for (auto& l : arr) {
                if (l.is_object() && ((l.value("home", std::string()) == home && l.value("target", std::string()) == target)
                    || (l.value("home", std::string()) == target && l.value("target", std::string()) == home))) continue;
                na.push_back(l);
            }
            na.push_back(J{{"platform", msg.platform}, {"home", home}, {"target", target}, {"mode", act}, {"active", true}});
            arr = na; save();
            return i18n_.tr(loc, "link.built", {{"home", home}, {"mode", modeText(act)}, {"target", target}});
        }
        return i18n_.tr(loc, "link.usage");
    }

    // ─── .me 第三人称动作（原版 DiceEvent.cpp:3184）──────────────────────
    // 群聊：trust > 4 直出动作，否则「人物卡名/昵称+动作」（不加名称包裹符）；
    // .me on/off 本群开关（群管，同 .group ±禁用me）。私聊：.me <群号> <动作> 远程代述。
    // 原版 getName(uid, gid)：.nn（本群→全局）→目标群名片→平台昵称；不取人物卡。
    std::string meNickname(const Message& msg, bool remote) const {
        std::string nick = getUserSetting(msg, "nick");
        if (nick.empty() && !cardScope(msg).empty())
            nick = getUserSettingOf(msg.senderId, "", "nick");
        if (!nick.empty()) return nick;
        if (!remote) return resolveNickDisplay(msg);

        // 私聊附带的昵称/名片不代表目标群；只查询缓存，避免同步平台请求阻塞回复。
        if (auto adapter = adapters_.getAdapter(msg.adapterId)) {
            const std::string native = msg.extra.is_object()
                ? msg.extra.value("__identity_native_sender", std::string()) : std::string();
            const json members = adapter->getMembers(msg.targetId);
            if (members.is_array()) for (const auto& member : members) {
                if (!member.is_object()) continue;
                auto id = member.find("user_id");
                if (id == member.end()) continue;
                std::string uid;
                if (id->is_string()) uid = id->get<std::string>();
                else if (id->is_number_integer()) uid = id->dump();
                if (uid.empty() || (uid != msg.senderId && (native.empty() || uid != native))) continue;
                for (const char* key : {"card", "nickname"}) {
                    auto value = member.find(key);
                    if (value != member.end() && value->is_string() && !value->get_ref<const std::string&>().empty())
                        return value->get<std::string>();
                }
                break;
            }
        }
        return msg.senderName.empty() ? lookupNick(msg.platform, msg.senderId) : msg.senderName;
    }

    std::optional<std::string> tryHandleMe(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("me", 0) != 0) return std::nullopt;
        if (cmd.size() > 2) { char c = cmd[2]; if (std::isalnum((unsigned char)c)) {
            // 保留完整插件命令优先规则，但允许原版私聊紧贴数字群号的写法。
            std::string low2 = toLower(trim(cmd.substr(2)));
            if (low2 != "on" && low2 != "off" &&
                !(msg.type == MessageType::kPrivate && c >= '0' && c <= '9')) return std::nullopt;
        } }
        std::string rest = trim(cmd.substr(2));
        Message sender = msg;
        sender.senderId = resolveAlias(msg.platform, msg.senderId);
        const bool self = msg.fromSelf || (msg.platform != "qq_official" && !msg.selfId.empty() &&
            (msg.senderId == msg.selfId || sender.senderId == msg.selfId));
        // 使用账号级骰主判定；官方群不能借公共号映射继承未经验证的 trust。
        const int trust = isMaster(msg) ? kTrustMaster : self ? kTrustSelf : senderTrust(sender);
        if (trust < 4) {
            for (const auto& name : globalDisabledCmds(msg))
                if (name == "me") return i18n_.tr(loc, "gate.me_global");
        }
        // 原版顺序：全局禁用 → on/off 开关 → 本群禁用。
        if (msg.type != MessageType::kPrivate) {
            std::string low = toLower(rest);
            if (low == "on" || low == "off") {
                if (trust < 4 && !senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
                bool disable = (low == "off");
                if (groupCmdDisabled(msg, "me") == disable)
                    return i18n_.tr(loc, disable ? "me.off_already" : "me.on_already");
                setGroupCmdDisabled(msg, "me", disable);
                return i18n_.tr(loc, disable ? "me.off" : "me.on");
            }
        }
        if (msg.type == MessageType::kPrivate) {
            // 原版 readDigit：群号与动作不必空格分隔，不转换为整数以避免溢出。
            const size_t digits = rest.find_first_not_of("0123456789");
            std::string gid = rest.substr(0, digits);
            if (gid.empty()) return i18n_.tr(loc, "me.private_usage");
            // 原版整数群号会去掉前导零；禁用检查与实际发送必须使用同一个群号。
            const size_t nonzero = gid.find_first_not_of('0');
            gid = nonzero == std::string::npos ? "0" : gid.substr(nonzero);
            Message gm = msg; gm.type = MessageType::kGroup; gm.targetId = gid;
            if (trust < 5 && (groupExternalMode(gm) || groupCmdDisabled(gm, "me")))
                return i18n_.tr(loc, "me.disabled");
            const std::string action = digits == std::string::npos ? std::string() : trim(rest.substr(digits));
            if (action.empty()) return i18n_.tr(loc, "me.empty");
            // 注意原版私聊与群聊相反：trust > 4 才带目标群昵称；普通用户仅发送动作。
            const std::string name = trust > 4 ? (self ? resolveSelfName(gm) : meNickname(gm, true)) : std::string();
            pushMessage(msg, MessageType::kGroup, gid, name + action);
            return i18n_.tr(loc, "me.sent");
        }
        if (groupCmdDisabled(msg, "me")) return i18n_.tr(loc, "me.disabled");
        if (rest.empty()) return i18n_.tr(loc, "me.empty");
        if (trust > 4) return rest;
        std::string name = cards_.boundCard(msg.senderId, cardScope(msg));
        if (name.empty() || name == "角色卡") name = meNickname(msg, false);
        return name + rest;
    }

    // ─── .ak 抉择分歧（原版 DiceEvent.cpp:2996 __Ank 列表）────────────────
    // .ak#标题 / .ak new 标题 新建；.ak+选项1|选项2 添加；.ak-序号 删除；
    // .ak= / .ak get 随机抽取并清空；.ak show 列出；.ak clr 清空。按窗口保存。
    std::optional<std::string> tryHandleAk(Locale loc, const Message& msg, const std::string& cmd) {
        std::string low = toLower(cmd);
        if (low.rfind("ak", 0) != 0) return std::nullopt;
        if (cmd.size() > 2) { char c = cmd[2]; if (std::isalnum((unsigned char)c)) return std::nullopt; }
        using J = nlohmann::json;
        const std::string gid = (msg.type == MessageType::kGroup && !msg.targetId.empty())
            ? msg.targetId : ("pm_" + msg.senderId);
        auto loadAk = [&]() {
            J j = J::object();
            try { std::string s = getGroupSettingFor(msg.platform, gid, "akData", msg.adapterId); if (!s.empty()) j = J::parse(s); } catch (...) {}
            if (!j.is_object()) j = J::object();
            if (!j.contains("items") || !j["items"].is_array()) j["items"] = J::array();
            return j;
        };
        auto saveAk = [&](const J& j) { setGroupSettingFor(msg.platform, gid, "akData", j.dump(), msg.adapterId); };
        auto listText = [&](const J& j) {
            std::string out; int i = 1;
            for (auto& e : j["items"]) if (e.is_string()) { out += (out.empty() ? "" : "\n") + std::to_string(i++) + ". " + e.get<std::string>(); }
            return out;
        };
        auto titleOf = [&](const J& j) { std::string tt = j.value("title", std::string()); return tt.empty() ? i18n_.tr(loc, "ak.default_title") : tt; };
        std::string rest = trim(cmd.substr(2));
        if (rest.empty()) return i18n_.tr(loc, "ak.usage");
        char sign = rest[0];
        std::string act; { std::istringstream iss(rest); iss >> act; act = toLower(act); }

        if (sign == '#' || act == "new") {
            std::string title = trim(sign == '#' ? rest.substr(1) : trim(rest.substr(3)));
            // 标题后可直接跟 +选项（.ak#标题+选项）
            std::string inline_add;
            if (auto p = title.find('+'); p != std::string::npos) { inline_add = title.substr(p + 1); title = trim(title.substr(0, p)); }
            J j = J::object(); j["title"] = title; j["items"] = J::array();
            if (!inline_add.empty()) {
                size_t q = 0;
                while (q <= inline_add.size()) {
                    size_t c = inline_add.find('|', q);
                    std::string it = trim(inline_add.substr(q, c == std::string::npos ? std::string::npos : c - q));
                    if (!it.empty()) j["items"].push_back(it);
                    if (c == std::string::npos) break; q = c + 1;
                }
            }
            saveAk(j);
            if (j["items"].empty()) return i18n_.tr(loc, "ak.created", {{"title", titleOf(j)}});
            return i18n_.tr(loc, "ak.added", {{"title", titleOf(j)}, {"list", listText(j)}});
        }
        if (sign == '+' || act == "add") {
            std::string items = trim(sign == '+' ? rest.substr(1) : trim(rest.substr(3)));
            if (items.empty()) return i18n_.tr(loc, "ak.add_empty");
            J j = loadAk();
            size_t q = 0;
            while (q <= items.size()) {
                size_t c = items.find('|', q);
                std::string it = trim(items.substr(q, c == std::string::npos ? std::string::npos : c - q));
                if (!it.empty()) j["items"].push_back(it);
                if (c == std::string::npos) break; q = c + 1;
            }
            saveAk(j);
            return i18n_.tr(loc, "ak.added", {{"title", titleOf(j)}, {"list", listText(j)}});
        }
        if (sign == '-' || act == "del") {
            std::string ns = trim(sign == '-' ? rest.substr(1) : trim(rest.substr(3)));
            J j = loadAk();
            int no = parseIntOr(ns, 0);
            if (no <= 0 || no > (int)j["items"].size()) return i18n_.tr(loc, "ak.num_err");
            j["items"].erase(j["items"].begin() + (no - 1));
            saveAk(j);
            return i18n_.tr(loc, "ak.deleted", {{"title", titleOf(j)}, {"list", listText(j).empty() ? i18n_.tr(loc, "ak.empty_list") : listText(j)}});
        }
        if (sign == '=' || act == "get") {
            J j = loadAk();
            if (j["items"].empty()) return i18n_.tr(loc, "ak.opt_empty");
            int n = (int)j["items"].size();
            int pick = engine_.roll("1d" + std::to_string(n)).modifiedTotal;
            std::string got = std::to_string(pick) + ". " + j["items"][pick - 1].get<std::string>();
            std::string all = listText(j);
            setGroupSettingFor(msg.platform, gid, "akData", "", msg.adapterId);   // 抽取后清空（原版行为）
            return i18n_.tr(loc, "ak.got", {{"title", titleOf(j)}, {"list", all}, {"get", got}});
        }
        if (act == "show") {
            J j = loadAk();
            return i18n_.tr(loc, "ak.show", {{"title", titleOf(j)}, {"list", listText(j).empty() ? i18n_.tr(loc, "ak.empty_list") : listText(j)}});
        }
        if (act == "clr" || act == "clear") {
            const std::string title = titleOf(loadAk());
            setGroupSettingFor(msg.platform, gid, "akData", "", msg.adapterId);
            return i18n_.tr(loc, "ak.cleared", {{"title", title}});
        }
        return i18n_.tr(loc, "ak.usage");
    }

    // ─── .nnn 随机改名（原版 DiceEvent.cpp:2935：抽随机姓名并设为昵称）──────
    // .nnn [cn|en|jp|enzh] —— 与 .name 抽同一组牌堆，并直接设为本群昵称。
    std::optional<std::string> tryHandleNNN(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("nnn", 0) != 0) return std::nullopt;
        std::istringstream args(cmd.substr(3));
        std::string type;
        args >> type;
        const std::string oldName = displayNameRaw(msg);
        std::string name = drawName(nameDeck(type));
        if (name.empty()) name = oldName;   // 自定义牌堆抽到空牌：保持原称呼
        else {
            const std::string bound = cards_.boundCard(msg.senderId, cardScope(msg));
            if (!bound.empty() && bound != name) cards_.renameCard(msg.senderId, bound, name);   // 与 .nn 一致：改绑定卡名
            setUserSetting(msg, "nick", name);
        }
        return i18n_.tr(loc, "fun.nn.set", {{"old", oldName}, {"new", name}});
    }

    /// @p number 是不是本骰娘的账号或账号后四位。
    bool isOwnNumber(const Message& msg, const std::string& number) const {
        std::string self = msg.selfId;
        if (self.empty()) if (const auto a = adapters_.getAdapter(msg.adapterId)) self = a->getLoginId();
        return !self.empty() && (number == self || (number.size() == 4 && self.ends_with(number)));
    }

    /// 群内 `.dismiss [骰娘账号或后四位]`；私聊、`.admin dismiss` 用群号指定要退出的群（@p remote）。
    std::string handleDismiss(Locale loc, const std::string& args, const Message& source, bool silent = false,
                              bool remote = false) {
        Message msg = source;
        const std::string text = trim(args), number = text.substr(0, text.find_first_not_of("0123456789"));
        if (remote || source.type == MessageType::kPrivate) {
            if (number.empty()) return i18n_.tr(loc, "dismiss.private");
            const auto targets = groupCommandTargets(source);
            const auto target = targets.find(number);
            if (target == targets.end()) return i18n_.tr(loc, "group.not_found", {{"group", number}});
            remote = true;
            msg.type = MessageType::kGroup;
            msg.targetId = number;
            msg.atList.clear();
            if (!msg.extra.is_object()) msg.extra = json::object();
            msg.extra.erase("role");
            msg.extra["__identity_native_target"] = target->second;
            for (const auto* key : {"left", "leaving", "__removed"})
                if (getGroupSetting(msg, key) == "1") return i18n_.tr(loc, "dismiss.away", {{"group", number}});
            silent = isGroupLocked(msg);
        } else if (!number.empty() && !isOwnNumber(msg, number)) {
            return "";   // 点名的是另一个骰娘
        }
        // 原版 .dismiss 仅 群管理/群主/邀请人/信任>2 可用（DiceEvent.cpp:955-964）。
        const bool host = !(remote && msg.platform == "qq_official") && senderIsGroupAdmin(msg);
        if (!host && !isMaster(source) && senderTrust(source) <= 2) return i18n_.tr(loc, "gate.no_perm");
        if (remote && !silent) pushMessage(msg, MessageType::kGroup, msg.targetId, applySelf(msg, i18n_.tr(resolver_.resolve(msg), "dismiss.leaving")));
        // 指令退群 —— 普通状态先回退群宣言，再随机延时退群。彻底禁用时
        // 不应在群内产生任何可见回复，改为静默立即退群。
        setGroupSetting(msg, "leaving", "1");
        setGroupSetting(msg, kLeaveRequestedAt, leaveRequestStamp());
        static thread_local std::mt19937 rng{std::random_device{}()};
        int delay = silent ? 0 : std::uniform_int_distribution<int>(10, 60)(rng);
        const std::string plat = msg.platform, gid = msg.targetId, aid = msg.adapterId;
        DICE_LOG_INFO(".dismiss：群 {} {}，{} 秒后退群", gid,
                      silent ? "完全禁用状态下静默执行" : "准备发送退群宣言", delay);
        auto dismissalContext = activeProcessingContext;
        if (dismissalContext.origin.userId.empty()) dismissalContext.origin = adapters_.logOrigin(msg);
        drogon::app().getLoop()->runAfter(static_cast<double>(delay), [this, plat, gid, aid, context=std::move(dismissalContext)]() {
            ProcessingScope originScope(context);
            auto a = adapters_.getAdapter(aid);
            if (aid.empty() && (!a || !a->isConnected()))
                for (auto& x : adapters_.allAdapters())
                    if (x->isConnected() && x->platform() == plat) { a = x; break; }
            const bool submitted = requestGroupLeave(a, gid, "指令 .dismiss", "dismiss");
            setGroupSettingFor(plat, gid, "leaving", "0", aid);
            if (!submitted) {
                setGroupSettingFor(plat, gid, kLeaveRequestedAt, "", aid);
                return;
            }
            setGroupSettingFor(plat, gid, "left", "1", aid);
            setGroupSettingFor(plat, gid, kLeaveRequestedAt, leaveRequestStamp(), aid);
            DICE_LOG_INFO(".dismiss：群 {} 的退群请求已提交，等待平台确认（记录保留）", gid);
        });
        if (remote) return i18n_.tr(loc, "group.target_result", {{"group", msg.targetId}, {"result", i18n_.tr(loc, "dismiss.leaving")}});
        return silent ? "" : i18n_.tr(loc, "dismiss.leaving");
    }

    // ─── .ri / .init 先攻（DND/COC，三系都有）────────────────
    #include "initiative_commands.inc"

    // ─── .sn 跑团名片（按模板设自己的群名片，青果/海豹）──────
    /// Non-destructive group configuration permission.  An inviter is a room
    /// host on every adapter because they are normally the person who knows how
    /// to operate the dice. Platform moderation actions use the stricter
    /// senderHasGroupModerationPrivilege() check below.
    bool senderIsGroupAdmin(const Message& msg) const {
        if (msg.fromSelf) return true;                               // 自控：用骰娘账号自身发指令视同群管理（操控者可信）
        if (isMaster(msg) || senderTrust(msg) >= 4) return true;
        if (msg.type == MessageType::kPrivate) return true;          // 原版：私聊恒真
        std::string role;
        try { role = toLower(trim(msg.extra.value("role", std::string()))); } catch (...) {}
        // 标准 OneBot 值 + 其他客户端的常见别名（creator/administrator）。
        if (role == "owner" || role == "admin" || role == "creator" || role == "administrator") return true;
        // 部分客户端在群消息里不带可信的 sender.role。通常消息进来时已先查明（needsSenderRole）；
        // 没查到时看适配器缓存，再异步补查一次（适配器内限频），下一次操作即可命中。
        if (msg.type == MessageType::kGroup && !msg.targetId.empty() && !msg.senderId.empty()) {
            if (auto a = adapters_.getAdapter(msg.adapterId)) {
                if (a->isGroupOwner(msg.targetId, msg.senderId) || a->isGroupAdmin(msg.targetId, msg.senderId))
                    return true;
                a->refreshMemberRole(msg.targetId, msg.senderId);
            }
        }
        // QQ 官方当前没有角色字段时会自然落到这里；未来网关提供可信
        // owner/admin 角色后，上面的通用 role/cache 路径无需再改权限模型。
        if (senderIsGroupInviter(msg)) return true;
        return false;
    }

    bool senderHasGroupModerationPrivilege(const Message& msg) const {
        if (msg.fromSelf || isMaster(msg)) return true;
        if (msg.type != MessageType::kGroup || msg.targetId.empty()) return false;
        std::string role;
        try { role = toLower(trim(msg.extra.value("role", std::string()))); } catch (...) {}
        if (role == "owner" || role == "admin" || role == "creator" || role == "administrator")
            return true;
        if (auto a = adapters_.getAdapter(msg.adapterId)) {
            if (a->isGroupOwner(msg.targetId, msg.senderId)
                || a->isGroupAdmin(msg.targetId, msg.senderId)) return true;
            a->refreshMemberRole(msg.targetId, msg.senderId);
        }
        return false;
    }

    // ─── .game 团务（复刻原版 DiceEvent.cpp:1396-1625 + DiceSession）────
    // 团数据与 Lua 的 msg.game/GameTable 同源，保存在 lua_mod.db conf。
    // 新会话采用 game:<群号> → __session → game:session:<id> 的两层映射，
    // 以复刻原版 DiceSessionManager「多个聊天窗口映射到同一 Session」的行为；
    // 未迁移的旧 game:<群号> 数据仍按单群会话读取。
public:
    struct GameConfBridge {
        std::function<std::string(const std::string& scope, const std::string& key)> get;
        std::function<void(const std::string& scope, const std::string& key, const std::string& val)> set;
        std::function<std::vector<std::pair<std::string, std::string>>(const std::string& scope)> all;
        std::function<bool(const std::string& scope, const std::string& key, const std::string& val)> setChecked;
    };
    void setGameConf(GameConfBridge b) { gameConf_ = std::move(b); }
    // Lua's old drawDeck(gid, uid, name) uses the same Session-owned state as
    // native .draw. Unscoped one-argument calls still use public decks only.
    std::string legacyDrawDeck(const Message& msg, const std::string& name) {
        if (name.empty() || isBlocked(msg) || isGroupDisabled(msg) || isGroupLocked(msg)
            || !groupFeatureEnabled(msg, "plugin")) return "";
        I18n::TemplateContextScope templateScope(
            [&](const std::string& key) { return templateContextValue(msg, key); },
            [&](const std::string& key) { return templateContextLength(msg, key); });
        if (auto card = drawSessionDeck(msg, name, resolver_.resolve(msg))) return *card;
        return deck_.drawFromDeck(name).value_or("{" + name + "}");
    }
private:
    GameConfBridge gameConf_;

    std::string gameGroupScope(const Message& msg) const { return "game:" + msg.targetId; }
    static std::string gameSessionScope(const std::string& id) { return "game:session:" + id; }
    static constexpr const char* gameIndexScope() { return "game:index"; }
    static std::mutex& gameSessionMutex() { static std::mutex m; return m; }
    std::string gameSessionId(const Message& msg) const {
        return gameConf_.get ? gameConf_.get(gameGroupScope(msg), "__session") : std::string();
    }
    std::string gameScope(const Message& msg) const {
        std::string id = gameSessionId(msg);
        return id.empty() ? gameGroupScope(msg) : gameSessionScope(id);
    }
    std::string gGet(const Message& msg, const std::string& k) const {
        const auto raw = gameConf_.get ? gameConf_.get(gameScope(msg), k) : std::string();
        nlohmann::json typed;
        if (legacy_conf::decode(raw, typed)) return typed.is_string() ? typed.get<std::string>() : typed.dump();
        return raw;
    }
    void gSet(const Message& msg, const std::string& k, const std::string& v) {
        if (gameConf_.set) gameConf_.set(gameScope(msg), k, v);
    }
    // 团是否存在且未暂关（掷骰轮盘、msg.game 语义与此一致）。
    bool gameActive(const Message& msg) const {
        if (msg.type != MessageType::kGroup || gGet(msg, "__name").empty()) return false;
        const auto raw = gameConf_.get ? gameConf_.get(gameScope(msg), "__closed") : std::string();
        if (raw.empty()) return true;
        json closed;
        if (!legacy_conf::decode(raw, closed)) closed = json::parse(raw, nullptr, false);
        return closed.is_boolean() && !closed.get<bool>();
    }
    /// 不放回牌堆跟着团务走；没有开团时跟着群，团暂时关闭时不可用。
    bool sessionDecksOpen(const Message& msg) const {
        return msg.type == MessageType::kGroup && gameConf_.set && (gGet(msg, "__name").empty() || gameActive(msg));
    }
    bool mayEditSessionDecks(const Message& msg) const {
        return gGet(msg, "__name").empty() || gameIsGm(msg, msg.senderId) || senderIsGroupAdmin(msg) || isMaster(msg);
    }
    bool saveSessionDecks(const Message& msg, const json& decks) {
        const auto text = decks.dump(), scope = gameScope(msg);
        if (gameConf_.setChecked) return gameConf_.setChecked(scope, "__decks", text);
        if (!gameConf_.set || !gameConf_.get) return false;
        gameConf_.set(scope, "__decks", text);
        return gameConf_.get(scope, "__decks") == text;
    }
    bool sessionDecks(const Message& msg, json& decks, std::string& error) {
        auto raw = gGet(msg, "__decks");
        if (raw.empty()) {
            // Earlier imports archived this data without activating it. Upgrade
            // only validated plain deck data and never reset an existing pool.
            raw = gGet(msg, "__legacy_decks");
            if (!raw.empty() && session_deck::decode(raw, decks, error)) {
                if (saveSessionDecks(msg, decks)) return true;
                error = "无法保存团务牌堆状态"; return false;
            }
        }
        return session_deck::decode(raw, decks, error);
    }
    std::optional<std::string> drawSessionDeck(const Message& msg, const std::string& name, Locale loc, int times = 1,
                                               bool* notice = nullptr) {
        // 牌堆已抽空、数据无效等提示不是抽到的牌，经 notice 告知调用方。
        const auto report = [&](std::string text) { if (notice) *notice = true; return text; };
        std::vector<std::string> cards;
        bool literalCards = false;
        {
            // Conf callbacks only take the storage mutex, not the Lua VM mutex.
            // Keep rendering/help expansion outside this lock to avoid VM/core
            // lock inversion and commit the draw before delivering its result.
            std::lock_guard<std::mutex> lock(gameSessionMutex());
            if (!sessionDecksOpen(msg)) return std::nullopt;
            json decks; std::string error;
            if (!sessionDecks(msg, decks, error)) return report(i18n_.tr(loc, "deck.session_invalid", {{"reason", error}}));
            const auto key = session_deck::findName(decks, name);
            if (key.empty()) return std::nullopt;
            literalCards = decks[key].value("literal", false);
            static thread_local std::mt19937_64 random{std::random_device{}()};
            for (int i = 0; i < times; ++i) {
                const auto result = session_deck::draw(decks[key], random);
                if (result.empty) {
                    if (cards.empty()) return report(i18n_.tr(loc, "deck.session_exhausted", {{"name", key}}));
                    break;
                }
                if (!result.ok) return report(i18n_.tr(loc, "deck.session_invalid", {{"reason", result.error}}));
                cards.push_back(result.text);
            }
            if (!saveSessionDecks(msg, decks)) return report(i18n_.tr(loc, "deck.session_save_failed"));
        }
        std::string text;
        for (const auto& card : cards) { if (!text.empty()) text += '\n'; text += literalCards ? card : deck_.expandText(card); }
        return text;
    }
    static std::vector<std::string> gList(const std::string& j) {
        std::vector<std::string> v;
        auto a = nlohmann::json::parse(j.empty() ? "[]" : j, nullptr, false);
        if (legacy_conf::isSet(a)) a = json(a["values"]);
        if (a.is_array()) for (const auto& e : a) {
            if (e.is_string()) v.push_back(e.get<std::string>());
            // Lua's msg.uid is numeric. Set:add(msg.uid) therefore persists a
            // JSON number, not a string; both must identify the same member.
            else if (e.is_number_integer() || e.is_number_unsigned()) v.push_back(e.dump());
        }
        return v;
    }
    static std::string gListDump(const std::vector<std::string>& v) {
        nlohmann::json a = nlohmann::json::array();
        for (auto& s : v) a.push_back(s);
        return a.dump();
    }
    std::string gameIdByCode(const std::string& code) const {
        if (!gameConf_.get || code.empty()) return "";
        auto j = nlohmann::json::parse(gameConf_.get(gameIndexScope(), "sessions"), nullptr, false);
        return j.is_object() && j.contains(code) && j[code].is_string() ? j[code].get<std::string>() : std::string();
    }
    void gameIndexSet(const std::string& code, const std::string& id) {
        if (!gameConf_.get || !gameConf_.set || code.empty()) return;
        auto j = nlohmann::json::parse(gameConf_.get(gameIndexScope(), "sessions"), nullptr, false);
        if (!j.is_object()) j = nlohmann::json::object();
        if (id.empty()) j.erase(code); else j[code] = id;
        gameConf_.set(gameIndexScope(), "sessions", j.dump());
    }
    std::string newGameCode() const {
        // 16 位 base36（大写字母 + 数字）= 约 83 bit；团名只是显示名，
        // 无法靠编号或名称推测接入凭证。避免混入小写，方便玩家抄写/核对团号。
        static constexpr char alphabet[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ";
        std::random_device rd;
        std::mt19937_64 rng((static_cast<unsigned long long>(rd()) << 32) ^ rd()
                            ^ static_cast<unsigned long long>(std::chrono::high_resolution_clock::now().time_since_epoch().count()));
        std::uniform_int_distribution<size_t> pick(0, sizeof(alphabet) - 2);
        std::string code;
        do {
            code.clear(); code.reserve(16);
            for (int i = 0; i < 16; ++i) code.push_back(alphabet[pick(rng)]);
        } while (!gameIdByCode(code).empty());
        return code;
    }
    std::vector<std::string> gameAreas(const std::string& sessionId) const {
        return gameConf_.get ? gList(gameConf_.get(gameSessionScope(sessionId), "__areas")) : std::vector<std::string>{};
    }
    void setGameAreas(const std::string& sessionId, const std::vector<std::string>& areas) {
        if (gameConf_.set) gameConf_.set(gameSessionScope(sessionId), "__areas", gListDump(areas));
    }
    void detachGameArea(const Message& msg) {
        std::string id = gameSessionId(msg);
        if (id.empty()) return;
        auto areas = gameAreas(id);
        areas.erase(std::remove(areas.begin(), areas.end(), msg.targetId), areas.end());
        setGameAreas(id, areas);
        if (gameConf_.set) gameConf_.set(gameGroupScope(msg), "__session", "");
    }
    void attachGameArea(const Message& msg, const std::string& id) {
        if (id.empty() || !gameConf_.set) return;
        detachGameArea(msg);   // 原版 open：本聊天窗口先从旧团脱离
        gameConf_.set(gameGroupScope(msg), "__session", id);
        auto areas = gameAreas(id);
        if (std::find(areas.begin(), areas.end(), msg.targetId) == areas.end()) areas.push_back(msg.targetId);
        setGameAreas(id, areas);
    }
    void clearGameScope(const std::string& scope) {
        if (!gameConf_.all || !gameConf_.set) return;
        for (auto& [k, _] : gameConf_.all(scope)) gameConf_.set(scope, k, "");
    }
    bool gameIsGm(const Message& msg, const std::string& uid) const {
        for (auto& u : gList(gGet(msg, "__gms"))) if (u == uid) return true;
        return false;
    }

    /// 轮盘骰（原版 DiceRoulette）：GM 为某面数启用后，本群 1dN 掷骰改为「袋中不放回
    /// 抽取」（袋=1..N 各 copies 份，抽空自动重填）。返回 nullopt=该面数没有轮盘。
    std::optional<int> rouletteDraw(const Message& msg, int face) {
        if (!gameActive(msg)) return std::nullopt;
        auto j = nlohmann::json::parse(gGet(msg, "__rou").empty() ? "{}" : gGet(msg, "__rou"), nullptr, false);
        if (!j.is_object()) return std::nullopt;
        std::string fk = std::to_string(face);
        if (!j.contains(fk) || !j[fk].is_object()) return std::nullopt;
        auto& r = j[fk];
        int copies = r.value("copies", 1);
        if (!r.contains("left") || !r["left"].is_array() || r["left"].empty()) {
            // 重填（首次或抽空后洗牌）
            nlohmann::json pool = nlohmann::json::array();
            for (int c = 0; c < copies; ++c) for (int i = 1; i <= face; ++i) pool.push_back(i);
            r["left"] = std::move(pool);
        }
        auto& left = r["left"];
        int idx = (int)(engine_.roll("1d" + std::to_string((int)left.size())).modifiedTotal - 1);
        if (idx < 0 || idx >= (int)left.size()) idx = 0;
        int val = left[idx].get<int>();
        left.erase(left.begin() + idx);
        if (!r.contains("hist") || !r["hist"].is_array()) r["hist"] = nlohmann::json::array();
        r["hist"].push_back(val);
        gSet(msg, "__rou", j.dump());
        return val;
    }

    std::optional<std::string> tryHandleGame(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("game", 0) != 0) return std::nullopt;
        // 前缀边界：.game / .game xx 才算；.gamela 等更长词放行给插件（.rp/.rpmode 同款教训）。
        if (cmd.size() > 4 && !std::isspace((unsigned char)cmd[4])) return std::nullopt;
        // 团号索引、群→会话映射及会话成员必须作为一个事务更新。这样两个群主同时
        // 开团时也会领到不同的随机团号，不会覆盖或串进同一会话。
        std::unique_lock<std::mutex> gameLock(gameSessionMutex());
        std::string rest = command_spacing::subcommand(trim(cmd.substr(4)), {"new"});
        const std::string nick = displayName(msg);
        if (msg.type != MessageType::kGroup) return i18n_.tr(loc, "game.group_only");
        std::string action = rest.substr(0, rest.find_first_of(" \t"));
        std::string arg = trim(rest.substr(action.size()));
        std::string lact = toLower(action);
        const std::string uid = msg.senderId;

        if (lact.empty()) return i18n_.tr(loc, "help.topic.game");
        if (lact == "new") {
            if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "game.master_denied", {{"nick", nick}});
            // 显示团名可以重复；接入凭证使用不可顺推的 16 位随机团号。当前群若已接入另一团，仅脱离该群，
            // 不会误终结仍在其他群进行的团。
            std::string name = arg.empty() ? (msg.targetId + "-" + std::to_string((long long)std::time(nullptr) % 100000)) : arg;
            std::string code = newGameCode();
            std::string sessionId = msg.targetId + "-" + std::to_string(std::chrono::high_resolution_clock::now().time_since_epoch().count());
            // 开团前在本群建立的牌堆带入新团。
            const std::string decks = gameSessionId(msg).empty() && gGet(msg, "__name").empty() ? gGet(msg, "__decks") : std::string();
            if (!gameSessionId(msg).empty()) detachGameArea(msg); else clearGameScope(gameGroupScope(msg));
            attachGameArea(msg, sessionId);
            clearGameScope(gameSessionScope(sessionId));
            if (!decks.empty()) gSet(msg, "__decks", decks);
            gSet(msg, "__name", name);
            gSet(msg, "__code", code);
            gSet(msg, "__gms", gListDump({uid}));   // 开团者即首任 GM（原版 newGame 由操作者主持）
            gSet(msg, "__areas", gListDump({msg.targetId}));
            gameIndexSet(code, sessionId);
            // 原版：团名以规则名和「-」开头时（COC7-黑水镇），本团使用该规则。
            std::string rule;
            for (size_t dash = name.rfind('-'); dash != std::string::npos && dash > 0; dash = name.rfind('-', dash - 1))
                if (const std::string prefix = name.substr(0, dash); rulePackByKey(prefix)) {
                    rule = "\n" + tryHandleSet(loc, msg, "set " + prefix).value_or("");
                    break;
                }
            return i18n_.tr(loc, "game.new", {{"game_id", name}})
                + "\n" + i18n_.tr(loc, "game.join_code", {{"code", code}}) + rule;
        }
        if (lact == "open") {
            std::string sessionId = arg.empty() ? gameSessionId(msg) : gameIdByCode(arg);
            if (sessionId.empty()) return i18n_.tr(loc, "game.not_exist", {{"game_id", arg.empty() ? "?" : arg}});
            std::string scope = gameSessionScope(sessionId);
            std::string name = gameConf_.get ? gameConf_.get(scope, "__name") : "";
            if (name.empty()) return i18n_.tr(loc, "game.not_exist", {{"game_id", arg.empty() ? "?" : arg}});
            bool gm = false;
            if (gameConf_.get) for (auto& g : gList(gameConf_.get(scope, "__gms"))) if (g == uid) { gm = true; break; }
            // 原版：在群内展开其他游戏领域仅允许该团 GM；管理员不绕过此限制。
            if (!gm) return i18n_.tr(loc, "game.not_master", {{"nick", nick}});
            attachGameArea(msg, sessionId);
            return i18n_.tr(loc, "game.area_open", {{"game_id", name}});
        }
        if (lact == "master") {
            if (gGet(msg, "__name").empty()) return i18n_.tr(loc, "game.void_here", {{"nick", nick}});
            auto gms = gList(gGet(msg, "__gms"));
            bool isGm = false; for (auto& g : gms) if (g == uid) { isGm = true; break; }
            if (!isGm) {
                // 原版：首个 GM 需 canRoomHost；已有 GM 时需群管
                bool allow = senderIsGroupAdmin(msg);
                if (!allow) return i18n_.tr(loc, "game.master_denied", {{"nick", nick}});
                gms.push_back(uid);
                gSet(msg, "__gms", gListDump(gms));
                return i18n_.tr(loc, "game.mastered", {{"nick", nick}});
            }
            std::string items;
            for (auto& g : gms) { if (!items.empty()) items += "\n"; items += personNameOf(msg, g) + "(" + g + ")"; }
            return i18n_.tr(loc, "game.master_list", {{"items", items}});
        }
        // 以下子指令需团存在（原版 thisGame() 判空 → strGameVoidHere）
        if (gGet(msg, "__name").empty()) return i18n_.tr(loc, "game.void_here", {{"nick", nick}});
        const std::string gname = gGet(msg, "__name");

        if (lact == "state") {
            auto gms = gList(gGet(msg, "__gms")), pls = gList(gGet(msg, "__pls"));
            std::string s = i18n_.tr(loc, "game.state_head", {{"game_id", gname}});
            s += "\nGM(" + std::to_string(gms.size()) + ")";
            for (auto& g : gms) s += " " + personNameOf(msg, g);
            s += "\nPL(" + std::to_string(pls.size()) + ")";
            for (auto& p : pls) s += " " + personNameOf(msg, p);
            if (!gGet(msg, "__closed").empty()) s += "\n" + i18n_.tr(loc, "game.state_closed");
            if (std::string code = gGet(msg, "__code"); !code.empty())
                s += "\n" + i18n_.tr(loc, "game.join_code", {{"code", code}});
            if (gameConf_.all) {
                std::string vars;
                for (auto& [k, val] : gameConf_.all(gameScope(msg)))
                    if (k.rfind("__", 0) != 0 && !val.empty()) vars += "\n  " + k + " = " + val;
                if (!vars.empty()) s += "\n" + i18n_.tr(loc, "game.state_vars") + vars;
            }
            return s;
        }
        if (lact == "set") {
            if (!gameIsGm(msg, uid)) return i18n_.tr(loc, "game.not_master", {{"nick", nick}});
            std::string item = arg, val;
            if (auto sp = arg.find_first_of(" \t="); sp != std::string::npos) {
                item = trim(arg.substr(0, sp)); val = trim(arg.substr(sp + 1));
            }
            if (item.empty()) return i18n_.tr(loc, "game.item_empty", {{"nick", nick}});
            if (val.empty()) {
                std::string cur = gGet(msg, item);
                return i18n_.tr(loc, "game.item_show", {{"set_item", item}, {"set_val", cur.empty() ? "-" : cur}});
            }
            gSet(msg, item, val);
            return i18n_.tr(loc, "game.item_set", {{"set_item", item}, {"set_val", val}});
        }
        if (lact == "join") {
            auto pls = gList(gGet(msg, "__pls"));
            for (auto& p : pls) if (p == uid) return i18n_.tr(loc, "game.player_already", {{"nick", nick}});
            pls.push_back(uid);
            gSet(msg, "__pls", gListDump(pls));
            return i18n_.tr(loc, "game.joined", {{"nick", nick}});
        }
        if (lact == "exit") {
            auto pls = gList(gGet(msg, "__pls")); auto gms = gList(gGet(msg, "__gms"));
            size_t b = pls.size() + gms.size();
            pls.erase(std::remove(pls.begin(), pls.end(), uid), pls.end());
            gms.erase(std::remove(gms.begin(), gms.end(), uid), gms.end());
            if (pls.size() + gms.size() == b) return i18n_.tr(loc, "game.not_joined", {{"nick", nick}});
            gSet(msg, "__pls", gListDump(pls)); gSet(msg, "__gms", gListDump(gms));
            return i18n_.tr(loc, "game.exited", {{"nick", nick}});
        }
        if (lact == "call") {
            if (!gameIsGm(msg, uid)) return i18n_.tr(loc, "game.not_master", {{"nick", nick}});
            auto pls = gList(gGet(msg, "__pls"));
            if (pls.empty()) return i18n_.tr(loc, "game.player_empty");
            std::string items;
            for (auto& p : pls) { if (!items.empty()) items += "\n"; items += "[CQ:at,qq=" + p + "]"; }
            return items;   // 原版 strGamePlayerCall = {items}
        }
        if (lact == "kick") {
            if (!gameIsGm(msg, uid)) return i18n_.tr(loc, "game.not_master", {{"nick", nick}});
            std::string tid;
            for (char c : arg) if (std::isdigit((unsigned char)c)) tid += c;
            auto pls = gList(gGet(msg, "__pls"));
            size_t b = pls.size();
            pls.erase(std::remove(pls.begin(), pls.end(), tid), pls.end());
            if (pls.size() == b) return i18n_.tr(loc, "game.kick_not_player", {{"nick", nick}, {"tid", tid}});
            gSet(msg, "__pls", gListDump(pls));
            return i18n_.tr(loc, "game.kicked", {{"tid", tid}});
        }
        if (lact == "close") {
            if (!gameIsGm(msg, uid) && !senderIsGroupAdmin(msg)) return i18n_.tr(loc, "game.not_master", {{"nick", nick}});
            std::string reopen = gGet(msg, "__code");
            // 共享团只关闭本群的“游戏领域”；其他已 .game open 的群仍继续使用同一团。
            if (!gameSessionId(msg).empty()) detachGameArea(msg);
            else gSet(msg, "__closed", "1");   // 兼容旧版单群存档
            return i18n_.tr(loc, "game.area_closed", {{"nick", nick}, {"game_id", reopen.empty() ? gname : reopen}});
        }
        if (lact == "over") {
            if (!gameIsGm(msg, uid) && !senderIsGroupAdmin(msg)) return i18n_.tr(loc, "game.not_master", {{"nick", nick}});
            std::string extra;
            std::vector<std::pair<Message, int>> closedLogs;
            // 原版 Dice! 的 .game over 会对仍在记录的团务日志执行 log_end。
            // 暂停中的日志不自动结束，和旧版 is_logging() 的语义一致。
            std::string sessionId = gameSessionId(msg);
            std::string sessionCode = gGet(msg, "__code");
            auto endRunningLog = [&](const Message& areaMsg, bool includeReply) {
                int activeLog = activeLogId(areaMsg);
                if (activeLog <= 0) return;
                try {
                    auto* st = db_.getLogStorage();
                    namespace orm = sqlite_orm;
                    if (st) {
                        auto row = st->get<GameLogRow>(activeLog);
                        row.status = 2;
                        st->update(row);
                        int count = (int)st->count<GameLogMessageRow>(
                            orm::where(orm::c(&GameLogMessageRow::logId) == activeLog));
                        std::string timer = timerSuffixStop(loc, areaMsg, activeLog);
                        setGroupSetting(areaMsg, "activeLog", "");
                        setGroupSetting(areaMsg, "activeLogName", "");
                        closedLogs.emplace_back(areaMsg, activeLog);
                        if (includeReply)
                            extra = "\n" + sessionReply(loc, "log.ended", activeLog, row.name, count) + timer;
                    }
                } catch (...) {
                    // 团务结束不能因日志站/历史数据异常而失败；日志仍可由 .log end 再次处理。
                }
            };
            if (sessionId.empty()) {
                endRunningLog(msg, true);
            } else {
                // 新日志库按群存档；共享团结束时逐一收尾各接入群仍在进行的记录。
                for (const auto& groupId : gameAreas(sessionId)) {
                    Message areaMsg = msg; areaMsg.targetId = groupId;
                    endRunningLog(areaMsg, groupId == msg.targetId);
                }
            }
            // 原版 sessions.over 会删除 SessionByName，并解除所有聊天窗口到该 Session 的映射。
            if (!sessionId.empty()) {
                for (const auto& groupId : gameAreas(sessionId)) {
                    Message areaMsg = msg; areaMsg.targetId = groupId;
                    if (gameConf_.set) gameConf_.set(gameGroupScope(areaMsg), "__session", "");
                }
                clearGameScope(gameSessionScope(sessionId));
                gameIndexSet(sessionCode, "");
            } else {
                clearGameScope(gameScope(msg));   // 兼容旧版单群存档
            }
            // Hooks may call Lua drawDeck/eventMsg and re-enter game handling.
            // Finish all native state changes, then release the game mutex.
            gameLock.unlock();
            for (const auto& [area, id] : closedLogs) publishClosedLog(area, id);
            return i18n_.tr(loc, "game.over", {{"game_id", gname}}) + extra;
        }
        if (lact == "rou") {
            std::string a2 = toLower(arg);
            auto rj = nlohmann::json::parse(gGet(msg, "__rou").empty() ? "{}" : gGet(msg, "__rou"), nullptr, false);
            if (!rj.is_object()) rj = nlohmann::json::object();
            if (!a2.empty() && std::isdigit((unsigned char)a2[0])) {
                if (!gameIsGm(msg, uid)) return i18n_.tr(loc, "game.not_master", {{"nick", nick}});
                int face = 0, copies = 1;
                size_t star = a2.find('*');
                try {
                    face = std::stoi(a2.substr(0, star));
                    if (star != std::string::npos) copies = std::stoi(a2.substr(star + 1));
                } catch (...) {}
                if (face <= 0 || copies <= 0 || face * copies > 100)
                    return i18n_.tr(loc, "game.roulette_too_big", {{"nick", nick}});
                rj[std::to_string(face)] = nlohmann::json{{"copies", copies}};
                gSet(msg, "__rou", rj.dump());
                return i18n_.tr(loc, "game.roulette_set", {{"face", std::to_string(face)}});
            }
            if (a2 == "hist") {
                if (rj.empty()) return i18n_.tr(loc, "game.roulette_empty");
                std::string hist;
                for (auto& [fk, r] : rj.items()) {
                    std::string line = "D" + fk + "=";
                    if (r.contains("hist") && r["hist"].is_array())
                        for (auto& h : r["hist"]) line += std::to_string(h.get<int>()) + " ";
                    if (!hist.empty()) hist += "\n";
                    hist += line;
                }
                return i18n_.tr(loc, "game.roulette_hist", {{"hist", hist}});
            }
            if (a2 == "reset") {
                if (!gameIsGm(msg, uid)) return i18n_.tr(loc, "game.not_master", {{"nick", nick}});
                for (auto& [fk, r] : rj.items()) { r.erase("left"); r.erase("hist"); }
                gSet(msg, "__rou", rj.dump());
                return i18n_.tr(loc, "game.roulette_reset");
            }
            if (a2 == "clr") {
                if (!gameIsGm(msg, uid)) return i18n_.tr(loc, "game.not_master", {{"nick", nick}});
                gSet(msg, "__rou", "");
                return i18n_.tr(loc, "game.roulette_clear");
            }
            return i18n_.tr(loc, "help.topic.game");
        }
        return i18n_.tr(loc, "help.topic.game");
    }

    // ─── 衍生属性上限（规则包 computed，数据驱动）────────────────
    // 全局合并的「规范名 → 公式」表，启动时由规则包 computed 区块覆盖/扩充
    // （loadRulePacks，与 alias 一样全局合并）。内置 COC7 三项作 seed，
    // 即使没有规则包也保持现状行为。⚠️ 注册仅启动期、attrMax 服务期并发读。
    static std::map<std::string, std::string> builtinComputed() {
        return {
            {"生命值", "(体质+体型)/10"},
            {"理智",   "99-克苏鲁神话?0"},   // 克苏鲁神话缺省按 0（?0），故 san 恒可算
            {"魔法值", "意志/5"},
        };
    }
    static std::map<std::string, std::string>& computedRegistry() {
        static std::map<std::string, std::string> reg = builtinComputed();
        return reg;
    }
    static void resetComputed() { computedRegistry() = builtinComputed(); }

    // ─── 技能默认值 + 内置派生关系 ─────────────────────
    /// COC7 技能默认值（原版 RDConstant.h SkillDefaultVal 全表移植）：未录入该技能时
    /// 检定按默认值（如 .ra 急救 → 30）。规则包 rules/*.json 可用 "defaults":{"技能":值}
    /// 增改（不同规则的默认值不同）。
    static std::map<std::string, int> builtinSkillDefaults() {
        return {
            {"会计", 5},   {"人类学", 1},   {"估价", 5},     {"考古学", 1},   {"作画", 5},
            {"摄影", 5},   {"表演", 5},     {"伪造", 5},     {"伪造文书", 5}, {"文学", 5},
            {"书法", 5},   {"乐理", 5},     {"厨艺", 5},     {"裁缝", 5},     {"理发", 5},
            {"建筑", 5},   {"舞蹈", 5},     {"酿酒", 5},     {"捕鱼", 5},     {"歌唱", 5},
            {"制陶", 5},   {"雕塑", 5},     {"杂技", 5},     {"风水", 5},     {"技术制图", 5},
            {"耕作", 5},   {"打字", 5},     {"速记", 5},     {"取悦", 15},    {"魅惑", 15},
            {"攀爬", 20},  {"计算机使用", 5}, {"克苏鲁神话", 0}, {"乔装", 5},   {"汽车驾驶", 20},
            {"电气维修", 10}, {"电子学", 1}, {"话术", 5},     {"鞭子", 5},     {"电锯", 10},
            {"斧", 15},    {"链锯", 10},    {"连枷", 10},    {"绞索", 15},    {"矛", 20},
            {"剑", 20},    {"手枪", 20},    {"步枪/霰弹枪", 25}, {"冲锋枪", 15}, {"弓术", 15},
            {"火焰喷射器", 10}, {"机关枪", 10}, {"重武器", 10}, {"急救", 30},  {"历史", 5},
            {"恐吓", 15},  {"跳跃", 20},    {"法律", 5},     {"图书馆使用", 20}, {"聆听", 20},
            {"锁匠", 1},   {"机械维修", 10}, {"医学", 1},    {"博物学", 10},  {"导航", 10},
            {"神秘学", 5}, {"操作重型机械", 1}, {"说服", 10}, {"飞行器驾驶", 1}, {"船驾驶", 1},
            {"精神分析", 1}, {"心理学", 10}, {"骑乘", 5},    {"地质学", 1},   {"化学", 1},
            {"生物学", 1}, {"数学", 10},    {"天文学", 1},   {"物理学", 1},   {"药学", 1},
            {"植物学", 1}, {"动物学", 1},   {"密码学", 1},   {"工程学", 1},   {"气象学", 1},
            {"司法科学", 1}, {"妙手", 10},  {"侦查", 25},    {"潜行", 20},    {"游泳", 20},
            {"投掷", 20},  {"追踪", 10},    {"驯兽", 5},     {"潜水", 1},     {"爆破", 1},
            {"读唇", 1},   {"催眠", 1},     {"炮术", 1},     {"斗殴", 25},
        };
    }
    /// 调用者须持有规则读/写锁，或处于单线程启动期；不得在此重复加锁。
    static std::map<std::string, int> normalizeDefaultsUnlocked(const std::map<std::string, int>& in) {
        std::map<std::string, int> out;
        for (auto& [k, v] : in) out[CharacterCardStore::canonicalUnlocked(k)] = v;
        return out;
    }
    static std::map<std::string, int>& defaultsRegistry() {
        static std::map<std::string, int> reg = normalizeDefaultsUnlocked(builtinSkillDefaults());
        return reg;
    }
    static void resetDefaults() { defaultsRegistry() = normalizeDefaultsUnlocked(builtinSkillDefaults()); }
    /// 规则包声明的派生公式（查询优先于 derivedRegistry；重载规则包时清空重建）。
    static std::map<std::string, std::string>& rulePackDerivedRegistry() {
        static std::map<std::string, std::string> m; return m;
    }
    /// 查技能默认值（canonical 后查表）。无则 nullopt。
    static std::optional<int> defaultAttr(const std::string& attr) {
        std::shared_lock<std::shared_mutex> lk(rulesLock());
        auto& reg = defaultsRegistry();
        auto it = reg.find(CharacterCardStore::canonicalUnlocked(attr));
        if (it != reg.end()) return it->second;
        return std::nullopt;
    }
    /// 内置派生关系（原版 mVariableCOC7）：未录入时按公式算。灵感=智力、
    /// 知识=教育、取悦=魅惑已由同义词归并覆盖；这里补 闪避=敏捷/2、母语=教育、
    /// 理智初始=意志（生命/魔法的公式在 builtinComputed）。
    static std::map<std::string, std::string> builtinDerived() {
        return {
            {"闪避", "敏捷/2"},
            {"母语", "教育"},
            {"理智", "意志"},
        };
    }

    /// model.xml 的衍生属性值（text='javascript' 翻成本程序 DSL）：属性名→公式。
    /// 读属性未显式设置时回退到此（如 闪避=敏捷/2、精神=意志*10、最大生命值=(体质+体型)/10）。
    static std::map<std::string, std::string>& derivedRegistry() { static std::map<std::string, std::string> m; return m; }

    // Keep Next's integer-division DSL while accepting explicit Math.floor/ceil,
    // safe numeric conditionals and short-circuit defaults from old XML models.
    std::optional<int> evalComputedFormula(const std::string& expr, const Message& msg,
            const std::function<std::optional<int>(const std::string&)>& lookOverride = {}) const {
        return model_formula::evaluate(expr, [&](const std::string& name) {
            const auto canonical = CharacterCardStore::canonical(name);
            return lookOverride ? lookOverride(canonical) : cards_.getAttr(msg.senderId, cardScope(msg), canonical);
        });
    }

    /// 渲染规则包自定义指令的输出模板。模板中的 `{表达式}` 占位会被
    /// 求值后替换；模板外文字原样输出，字面量 `\n` 转真换行。表达式 DSL 支持：
    ///   数字 / '字符串' 或 "字符串" / NdM 掷骰(dM=1dM) / 属性名(取本人卡值) /
    ///   arg(指令后跟随的参数文本) / 全局变量(nick/user/group/self/date/time) /
    ///   函数 min(a,b,…)/max(a,b,…)/abs(x) / + - * / / 比较(< <= > >= == !=) /
    ///   三元 ?: / 括号。比较与三元用于做「成功/失败」之类判定。同一次渲染内，
    ///   相同掷骰 token 只摇一次（如 `{d100}` 与 `{d100<=力量}` 共用同一结果）。
    ///   引用缺失属性 → 整条渲染失败返回 nullopt（调用方回报提示）。
    std::optional<std::string> renderCustomCmd(const std::string& tmpl, const Message& msg,
                                               const std::string& arg,
                                               const std::map<std::string, int>* mockAttrs = nullptr) const {
        using Val = std::variant<long, std::string>;
        // 引擎掷骰缓存：token(如 "1d100") → 总点数，保证同 token 一次渲染只摇一次。
        auto diceCache = std::make_shared<std::map<std::string, long>>();
        std::function<long(const std::string&)> roll =
            [this, diceCache](const std::string& tok) -> long {
                auto it = diceCache->find(tok);
                if (it != diceCache->end()) return it->second;
                auto r = engine_.roll(tok);
                long v = r.ok() ? r.modifiedTotal : 0;
                (*diceCache)[tok] = v;
                return v;
            };
        // 属性求值：测试模式(mockAttrs!=null)用模拟值，否则取本人卡值。
        std::function<std::optional<long>(const std::string&)> lookAttr =
            [this, &msg, mockAttrs](const std::string& name) -> std::optional<long> {
                if (mockAttrs) { auto it = mockAttrs->find(name);
                    return it != mockAttrs->end() ? std::optional<long>((long)it->second) : std::nullopt; }
                return cards_.getAttr(msg.senderId, cardScope(msg), name);
            };
        // 全局/模板变量（字符串值）：与 applySelf 同源，可在自定义指令输出里引用 {nick} 等。
        std::function<std::optional<std::string>(const std::string&)> globalVar =
            [this, &msg](const std::string& name) -> std::optional<std::string> {
                if (name == "nick" || name == "昵称" || name == "名字") return displayNameRaw(msg);
                if (name == "user" || name == "qq")                    return msg.senderId;
                if (name == "group" || name == "群号")                 return msg.targetId;
                if (name == "self" || name == "骰娘")                  return resolveSelfCall(msg);
                if (name == "date" || name == "time" || name == "日期" || name == "时间") {
                    const char* fmt = (name == "date" || name == "日期") ? "%Y-%m-%d" : "%H:%M:%S";
                    return utils::formatTimeInTimezone(std::time(nullptr), fmt);
                }
                return std::nullopt;
            };

        struct P {
            const std::string& s; size_t i = 0; bool fail = false;
            std::function<long(const std::string&)>& roll;
            std::function<std::optional<long>(const std::string&)>& lookAttr;
            std::function<std::optional<std::string>(const std::string&)>& globalVar;
            const std::string& arg;

            static bool isNum(const Val& v) { return std::holds_alternative<long>(v); }
            static long toNum(const Val& v) {
                if (auto p = std::get_if<long>(&v)) return *p;
                try { return std::stol(std::get<std::string>(v)); } catch (...) { return 0; }
            }
            static std::string toStr(const Val& v) {
                if (auto p = std::get_if<long>(&v)) return std::to_string(*p);
                return std::get<std::string>(v);
            }
            static bool truthy(const Val& v) {
                if (auto p = std::get_if<long>(&v)) return *p != 0;
                return !std::get<std::string>(v).empty();
            }
            void skip() { while (i < s.size() && s[i] == ' ') ++i; }
            long readNum() { long v = 0; while (i < s.size() && std::isdigit((unsigned char)s[i])) v = v * 10 + (s[i++] - '0'); return v; }

            Val primary() {
                skip();
                if (i < s.size() && s[i] == '(') { ++i; Val v = expr(); skip(); if (i < s.size() && s[i] == ')') ++i; return v; }
                if (i < s.size() && (s[i] == '\'' || s[i] == '"')) {   // 字符串字面量
                    char q = s[i++]; size_t st = i; while (i < s.size() && s[i] != q) ++i;
                    std::string str = s.substr(st, i - st); if (i < s.size()) ++i; return Val{str};
                }
                if (i < s.size() && std::isdigit((unsigned char)s[i])) {   // 数字 或 NdM
                    size_t st = i; readNum();
                    if (i < s.size() && (s[i] == 'd' || s[i] == 'D') && i + 1 < s.size() && std::isdigit((unsigned char)s[i + 1])) {
                        ++i; readNum(); return Val{roll(s.substr(st, i - st))};
                    }
                    return Val{(long)std::stol(s.substr(st, i - st))};
                }
                if (i + 1 < s.size() && (s[i] == 'd' || s[i] == 'D') && std::isdigit((unsigned char)s[i + 1])) {  // dM = 1dM
                    size_t st = i; ++i; readNum(); return Val{roll("1" + s.substr(st, i - st))};
                }
                size_t st = i;                                          // 标识符（函数 / 属性名 / arg / 全局变量）
                while (i < s.size()) { char c = s[i];
                    if (c == '+' || c == '-' || c == '*' || c == '/' || c == '(' || c == ')' ||
                        c == '<' || c == '>' || c == '=' || c == '!' || c == '?' || c == ':' ||
                        c == ',' || c == ' ' || c == '\'' || c == '"') break; ++i; }
                std::string name = s.substr(st, i - st);
                if (name.empty()) { fail = true; return Val{0L}; }
                skip();
                if (i < s.size() && s[i] == '(') {                      // 函数调用 fn(a, b, …)
                    ++i; std::vector<Val> args; skip();
                    if (!(i < s.size() && s[i] == ')')) {
                        args.push_back(expr()); skip();
                        while (i < s.size() && s[i] == ',') { ++i; args.push_back(expr()); skip(); }
                    }
                    if (i < s.size() && s[i] == ')') ++i; else { fail = true; return Val{0L}; }
                    return callFn(name, args);
                }
                if (name == "arg" || name == "参数") return Val{arg};
                if (auto g = globalVar(name)) return Val{*g};           // 全局/模板变量（字符串）
                auto v = lookAttr(CharacterCardStore::canonical(name));
                if (v) return Val{(long)*v};
                fail = true; return Val{0L};                            // 属性缺失 → 失败
            }
            Val callFn(const std::string& fn, std::vector<Val>& a) {
                if ((fn == "min" || fn == "max") && !a.empty()) {
                    long r = toNum(a[0]);                              // 手写 min/max，避开 windows.h 宏
                    for (size_t k = 1; k < a.size(); ++k) { long x = toNum(a[k]); r = (fn == "min") ? (x < r ? x : r) : (x > r ? x : r); }
                    return Val{r};
                }
                if (fn == "abs" && a.size() == 1) { long x = toNum(a[0]); return Val{x < 0 ? -x : x}; }
                fail = true; return Val{0L};                            // 未知函数 / 参数不符 → 失败
            }
            Val unary() { skip(); if (i < s.size() && s[i] == '-') { ++i; return Val{-toNum(unary())}; } return primary(); }
            Val muldiv() { Val v = unary(); skip();
                while (i < s.size() && (s[i] == '*' || s[i] == '/')) { char op = s[i++]; long a = toNum(v), b = toNum(unary());
                    v = Val{op == '*' ? a * b : (b != 0 ? a / b : 0)}; skip(); } return v; }
            Val addsub() { Val v = muldiv(); skip();
                while (i < s.size() && (s[i] == '+' || s[i] == '-')) { char op = s[i++]; Val r = muldiv();
                    if (op == '+' && (!isNum(v) || !isNum(r))) v = Val{toStr(v) + toStr(r)};   // 任一为串 → 拼接
                    else v = Val{op == '+' ? toNum(v) + toNum(r) : toNum(v) - toNum(r)}; skip(); } return v; }
            Val compare() { Val v = addsub(); skip();
                while (i < s.size()) {
                    std::string op;
                    if (i + 1 < s.size() && (s[i] == '<' || s[i] == '>' || s[i] == '=' || s[i] == '!') && s[i + 1] == '=') { op = s.substr(i, 2); i += 2; }
                    else if (s[i] == '<' || s[i] == '>') { op = s.substr(i, 1); ++i; }
                    else break;
                    Val r = addsub(); bool both = isNum(v) && isNum(r); long res = 0;
                    long a = 0, b = 0; std::string sa, sb;
                    if (both) { a = std::get<long>(v); b = std::get<long>(r); } else { sa = toStr(v); sb = toStr(r); }
                    if (op == "<")  res = both ? (a < b)  : (sa < sb);
                    else if (op == ">")  res = both ? (a > b)  : (sa > sb);
                    else if (op == "<=") res = both ? (a <= b) : (sa <= sb);
                    else if (op == ">=") res = both ? (a >= b) : (sa >= sb);
                    else if (op == "==") res = both ? (a == b) : (sa == sb);
                    else if (op == "!=") res = both ? (a != b) : (sa != sb);
                    v = Val{res}; skip();
                } return v; }
            Val ternary() { Val c = compare(); skip();
                if (i < s.size() && s[i] == '?') { ++i; Val a = ternary(); skip();
                    if (i < s.size() && s[i] == ':') ++i; Val b = ternary(); return truthy(c) ? a : b; }
                return c; }
            Val expr() { return ternary(); }
        };

        std::string out; out.reserve(tmpl.size() + 16);
        for (size_t k = 0; k < tmpl.size(); ++k) {
            if (tmpl[k] == '\\' && k + 1 < tmpl.size() && tmpl[k + 1] == 'n') { out += '\n'; ++k; continue; }
            if (tmpl[k] != '{') { out += tmpl[k]; continue; }
            size_t end = tmpl.find('}', k);
            if (end == std::string::npos) { out += tmpl.substr(k); break; }
            std::string inner = tmpl.substr(k + 1, end - k - 1);
            P p{inner, 0, false, roll, lookAttr, globalVar, arg};
            Val v = p.expr();
            if (p.fail) return std::nullopt;
            out += P::toStr(v);
            k = end;
        }
        return out;
    }

    /// Maximum for a "capped" attribute (hp/san/mp …). Priority:
    ///   1) explicit cap stored via ".st hp4/10" (user_settings "max:<canon>")
    ///   2) rule-pack computed formula (computedRegistry / evalComputedFormula)
    ///   3) fall back to the current value so these stats ALWAYS show "/max".
    /// Non-capped attributes (力量/敏捷/…) return nullopt → shown plain.
    // 某「当前值属性」（生命值/理智/魔法值）对应的「显式上限属性」入口名列表。
    // 用各种常见写法逐个 getAttr —— getAttr 内部按 canonical 解析，用哪个名字存就用同一个
    // 名字读得到（绕开各 mod 全局别名冲突导致 生命值上限↔生命上限↔最大生命值 互相打架的问题）。
    // 返回空=该属性无「上限」概念。
    static std::vector<std::string> explicitMaxNamesFor(const std::string& curCanon) {
        const std::string HP  = "\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc";          // 生命值
        const std::string SAN = "\xe7\x90\x86\xe6\x99\xba";                       // 理智
        const std::string MP  = "\xe9\xad\x94\xe6\xb3\x95\xe5\x80\xbc";          // 魔法值
        if (curCanon == HP)  return {
            "\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc\xe4\xb8\x8a\xe9\x99\x90",       // 生命值上限
            "\xe7\x94\x9f\xe5\x91\xbd\xe4\xb8\x8a\xe9\x99\x90",                   // 生命上限
            "\xe6\x9c\x80\xe5\xa4\xa7\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc",       // 最大生命值
            "hpmax", "maxhp" };
        if (curCanon == SAN) return {
            "\xe7\x90\x86\xe6\x99\xba\xe4\xb8\x8a\xe9\x99\x90",                   // 理智上限
            "\xe7\x90\x86\xe6\x99\xba\xe5\x80\xbc\xe4\xb8\x8a\xe9\x99\x90",       // 理智值上限
            "\xe6\x9c\x80\xe5\xa4\xa7\xe7\x90\x86\xe6\x99\xba\xe5\x80\xbc",       // 最大理智值
            "sanmax", "maxsan" };
        if (curCanon == MP)  return {
            "\xe9\xad\x94\xe6\xb3\x95\xe5\x80\xbc\xe4\xb8\x8a\xe9\x99\x90",       // 魔法值上限
            "\xe9\xad\x94\xe6\xb3\x95\xe4\xb8\x8a\xe9\x99\x90",                   // 魔法上限
            "\xe6\x9c\x80\xe5\xa4\xa7\xe9\xad\x94\xe6\xb3\x95\xe5\x80\xbc",       // 最大魔法值
            "mpmax", "maxmp" };
        return {};
    }

    std::optional<int> attrMax(const std::string& canon, const Message& msg) const {
        // 0. 显式「上限属性」最优先：用户用 .st hpmax=20 / 生命值上限=20 / 最大生命值=20
        //    在卡上录入的上限，以它为准；没录入才往下走推导（如体质换算）。
        for (const auto& mxName : explicitMaxNamesFor(canon))
            if (auto v = cards_.getAttr(msg.senderId, cardScope(msg), mxName)) return *v;
        std::string stored = getUserSetting(msg, "max:" + canon);
        if (!stored.empty()) { try { return std::stoi(stored); } catch (...) {} }
        std::string formula;                               // 在读锁内取出公式副本，再脱锁求值
        {
            std::shared_lock<std::shared_mutex> lk(rulesLock());
            auto& reg = computedRegistry();
            auto it = reg.find(canon);
            if (it == reg.end()) return std::nullopt;      // 非衍生属性
            formula = it->second;
        }
        if (auto v = evalComputedFormula(formula, msg)) return *v;   // 公式求值成功
        if (auto cur = cards_.getAttr(msg.senderId, cardScope(msg), canon)) return *cur;  // 裸引用缺失 → 回退当前值
        return std::nullopt;
    }

    /// The group's configured .sn attribute tokens (e.g. {"hp","san","dex"}),
    /// or the default if none set.
    static std::vector<std::string> snTokens(const std::string& v) {
        std::vector<std::string> toks;
        std::istringstream iss(v.empty() ? std::string("hp san dex") : v);
        std::string t; while (iss >> t) toks.push_back(t);
        if (toks.empty()) toks = {"hp", "san", "dex"};
        return toks;
    }
    std::vector<std::string> snAttrs(const Message& msg) const {
        return snTokens(getGroupSetting(msg, "snAttrs"));
    }

    // Use the original display name when the platform echoes the last card we set.
    Message snNameContext(const Message& msg) const {
        Message context = msg;
        const auto current = groupCardOf(msg);
        if (!current.empty() && current == getUserSetting(msg, "snLastCard")) {
            const auto base = getUserSetting(msg, "snBaseName");
            context.extra["card"] = base;
            if (context.senderName == current) context.senderName = base;
        }
        return context;
    }
    void sendSnCard(const Message& msg, const std::string& card) {
        if (msg.platform == "qq_official") return;
        if (auto ad = adapters_.getAdapter(msg.adapterId)) {
            const auto base = resolveNickDisplay(snNameContext(msg));
            ad->setGroupCard(msg.targetId, msg.senderId, card);
            setUserSetting(msg, "snBaseName", base);
            setUserSetting(msg, "snLastCard", card);
        }
    }

    std::optional<int> snAttrValue(const Message& msg, const std::string& attr) const {
        const auto canonical = CharacterCardStore::canonical(attr);
        // .st saves DND skill modifiers separately from ability scores and HP.
        if (dndModeOn(msg) && !isDndCardSpecialInput(attr)) {
            if (auto value = dndSkillValue(msg, attr)) return value;
        } else if (auto value = cards_.getAttr(msg.senderId, cardScope(msg), attr)) {
            return value;
        }
        return evalStrAttr(msg, canonical);
    }

    /// Render the group card from an attribute-token list:
    ///   "<nick> hp10/10 san60/94 dex70"  (cur/max for hp/san/mp, plain otherwise)
    std::string renderSnAttrs(const Message& msg, const std::vector<std::string>& toks) {
        std::string out = displayNameRaw(snNameContext(msg));   // 设群名片：用原始名，不加 <>
        for (const auto& tok : toks) {
            auto v = snAttrValue(msg, tok);
            if (!v) continue;                          // skip attributes the card lacks
            out += " " + tok + std::to_string(*v);
            if (auto mx = attrMax(CharacterCardStore::canonical(tok), msg)) out += "/" + std::to_string(*mx);
        }
        return out;
    }

    /// Personal free-form template (back-compat): {nick} + {attr} placeholders.
    std::string renderSn(const Message& msg, const std::string& tmpl) {
        std::string out;
        for (size_t i = 0; i < tmpl.size();) {
            if (tmpl[i] == '{') {
                size_t e = tmpl.find('}', i + 1);
                if (e == std::string::npos) { out += tmpl[i++]; continue; }
                std::string t = tmpl.substr(i + 1, e - i - 1);
                if (t == "nick") out += resolveNickDisplay(snNameContext(msg));   // 名片模板：群名片/QQ昵称
                else out += std::to_string(snAttrValue(msg, t).value_or(0));
                i = e + 1;
            } else out += tmpl[i++];
        }
        return out;
    }

    // .setsn <属性...>：群主/管理员配置本群 .sn 名片用哪些属性（最多5条，默认 hp san dex）。
    std::optional<std::string> tryHandleSetsn(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("setsn", 0) != 0) return std::nullopt;
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "sn.group_only");
        std::string rest = trim(cmd.substr(5));
        std::string lr = toLower(rest);
        if (rest.empty() || lr == "show") {
            std::string cur; for (auto& t : snAttrs(msg)) { if (!cur.empty()) cur += " "; cur += t; }
            return i18n_.tr(loc, "setsn.show", {{"attrs", cur}});
        }
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "setsn.no_perm");
        if (lr == "clr" || lr == "clear" || lr == "off") {
            setGroupSetting(msg, "snAttrs", "");
            return i18n_.tr(loc, "setsn.cleared");
        }
        std::vector<std::string> toks; std::istringstream iss(rest); std::string t;
        while (iss >> t && toks.size() < 5) toks.push_back(t);
        if (toks.empty()) return i18n_.tr(loc, "setsn.usage");
        std::string joined; for (auto& x : toks) { if (!joined.empty()) joined += " "; joined += x; }
        setGroupSetting(msg, "snAttrs", joined);
        return i18n_.tr(loc, "setsn.set", {{"attrs", joined}});
    }

    // 渲染当前 .sn 名片：优先个人模板（含 {属性}），否则用群配置的属性列表。
    std::string renderCurrentSn(const Message& msg) {
        std::string tmpl = getUserSetting(msg, "snTemplate");
        if (!tmpl.empty()) return renderSn(msg, tmpl);
        const auto personal = getUserSetting(msg, "snPersonalAttrs");
        return renderSnAttrs(msg, personal.empty() ? snAttrs(msg) : snTokens(personal));
    }
    // Automatic updates must not replace a group card with just a name or
    // fabricated zeroes when none of the selected attributes have been entered.
    bool hasCurrentSnAttribute(const Message& msg) const {
        const auto tmpl = getUserSetting(msg, "snTemplate");
        if (!tmpl.empty()) {
            for (size_t i = 0; (i = tmpl.find('{', i)) != std::string::npos;) {
                const auto end = tmpl.find('}', i + 1);
                if (end == std::string::npos) break;
                const auto attr = tmpl.substr(i + 1, end - i - 1);
                if (attr != "nick" && snAttrValue(msg, attr).has_value()) return true;
                i = end + 1;
            }
            return false;
        }
        const auto personal = getUserSetting(msg, "snPersonalAttrs");
        for (const auto& attr : personal.empty() ? snAttrs(msg) : snTokens(personal))
            if (snAttrValue(msg, attr).has_value()) return true;
        return false;
    }
    // 把当前名片静默应用到群（不返回提示）。官方 QQ 没有这个接口。
    void applySnCard(const Message& msg) {
        if (msg.platform == "qq_official" || !hasCurrentSnAttribute(msg)) return;
        sendSnCard(msg, renderCurrentSn(msg));
    }
    void rememberOfficialSn(const Message& msg) {
        if (msg.platform == "qq_official") setUserSetting(msg, "snPinned", "1");
    }
    static std::string compactSnCard(std::string text) {
        std::string collapsed;
        bool pendingSpace = false;
        for (unsigned char c : text) {
            if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
                pendingSpace = !collapsed.empty();
                continue;
            }
            if (pendingSpace) { collapsed += ' '; pendingSpace = false; }
            collapsed += static_cast<char>(c);
        }
        constexpr int kMaxRunes = 120;
        size_t bytes = 0;
        int runes = 0;
        while (bytes < collapsed.size() && runes < kMaxRunes) {
            const unsigned char lead = static_cast<unsigned char>(collapsed[bytes]);
            const size_t width = lead < 0x80 ? 1 : (lead & 0xE0) == 0xC0 ? 2
                : (lead & 0xF0) == 0xE0 ? 3 : (lead & 0xF8) == 0xF0 ? 4 : 1;
            if (bytes + width > collapsed.size()) break;
            bytes += width;
            ++runes;
        }
        if (bytes < collapsed.size()) {
            collapsed.resize(bytes);
            collapsed += "…";
        }
        return collapsed;
    }
    bool snAutoOn(const Message& msg) const {
        auto* storage = db_.getStorage();
        if (!storage) return false;
        try {
            namespace orm = sqlite_orm;
            const auto rows = storage->get_all<UserSettingRow>(orm::where(
                orm::c(&UserSettingRow::userId) == msg.senderId
                and orm::c(&UserSettingRow::groupId) == cardScope(msg)
                and orm::c(&UserSettingRow::key) == std::string("snAuto")));
            // Old versions persisted an empty value for explicit opt-out.
            // Only an absent row inherits the global default.
            if (!rows.empty()) return rows.front().value == "1";
        } catch (...) { return false; }
        return msg.type == MessageType::kGroup && cfg_.get<bool>("dice/sn_auto", false);
    }
    // .st 改卡后调用：个人选择优先，否则继承后台默认值。
    void maybeAutoSn(const Message& msg) {
        if (msg.type == MessageType::kPrivate || msg.targetId.empty()) return;
        if (snAutoOn(msg)) applySnCard(msg);
    }

    std::string handleSn(Locale loc, const std::string& args, const Message& msg) {
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "sn.group_only");
        snAcknowledgment_ = true;
        std::string a = trim(args), la = toLower(a);
        if (la == "off" || la == "clr") {
            setUserSetting(msg, "snTemplate", "");
            setUserSetting(msg, "snPersonalAttrs", "");
            setUserSetting(msg, "snAuto", "0");   // 明确关闭，不继承后台默认值
            setUserSetting(msg, "snPinned", "");
            if (msg.platform != "qq_official")
                if (auto ad = adapters_.getAdapter(msg.adapterId)) ad->setGroupCard(msg.targetId, msg.senderId, "");
            return i18n_.tr(loc, "sn.cleared");
        }
        // .sn auto [on|off]：监听属性变化、实时更新群名片。
        auto [w0, w1] = splitCommand(a);
        if (toLower(trim(w0)) == "auto") {
            std::string onoff = toLower(trim(w1));
            if (onoff == "off" || onoff == "clr") {
                setUserSetting(msg, "snAuto", "0");
                return i18n_.tr(loc, "sn.auto_off");
            }
            setUserSetting(msg, "snAuto", "1");
            rememberOfficialSn(msg);
            applySnCard(msg);   // 立即同步一次；官方 QQ 改为回复顶部展示
            const std::string card = renderCurrentSn(msg);
            return i18n_.tr(loc, msg.platform == "qq_official"
                ? (officialSnBannerStyle(msg) == "off" ? "sn.saved_official_hidden" : "sn.auto_on_official") : "sn.auto_on",
                {{"card", card}});
        }
        if (!a.empty()) {
            const bool isTemplate = a.find('{') != std::string::npos;
            setUserSetting(msg, "snTemplate", isTemplate ? a : "");
            setUserSetting(msg, "snPersonalAttrs", isTemplate ? "" : a);
        }
        const std::string card = renderCurrentSn(msg);
        rememberOfficialSn(msg);
        sendSnCard(msg, card);
        return i18n_.tr(loc, msg.platform == "qq_official"
            ? (officialSnBannerStyle(msg) == "off" ? "sn.saved_official_hidden" : "sn.done_official") : "sn.done", {{"card", card}});
    }

    // ─── .welcome 入群欢迎词（骰主设置，存 group_settings）────
    std::string handleWelcome(Locale loc, const std::string& args, const Message& msg) {
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "welcome.private");
        std::string a = trim(args), la = toLower(a);
        if (a.empty() || la == "show") {
            std::string w = getGroupSetting(msg, "welcome");
            if (w.empty()) return i18n_.tr(loc, "welcome.none");
            std::string info = i18n_.tr(loc, "welcome.show", {{"text", w}});
            auto wd = getGroupSetting(msg, "welcome_delay");
            auto wc = getGroupSetting(msg, "welcome_cooldown");
            if (!wd.empty()) info += " " + i18n_.tr(loc, "welcome.delay_info", {{"sec", wd}});
            if (!wc.empty()) info += " " + i18n_.tr(loc, "welcome.cd_info", {{"sec", wc}});
            return info;
        }
        // 设置/关闭欢迎词需群管权限（原版 canRoomHost 门控开关类指令）。
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        // .welcome delay <sec>
        if (la.rfind("delay ", 0) == 0) {
            std::string val = trim(args.substr(6));
            if (val.empty() || val == "0") { setGroupSetting(msg, "welcome_delay", ""); return i18n_.tr(loc, "welcome.delay_off"); }
            int sec = 0; try { sec = std::stoi(val); } catch (...) { return i18n_.tr(loc, "welcome.bad_value"); }
            int globalMin = scoped_settings::resolveSection(
                cfg_.getAll(), "events", msg.platform, msg.adapterId).value("welcome_min_delay", 0);
            if (sec < globalMin) return i18n_.tr(loc, "welcome.below_min", {{"min", std::to_string(globalMin)}});
            if (sec > 300) return i18n_.tr(loc, "welcome.bad_range");
            setGroupSetting(msg, "welcome_delay", std::to_string(sec));
            return i18n_.tr(loc, "welcome.delay_set", {{"sec", std::to_string(sec)}});
        }
        // .welcome cd <sec>
        if (la.rfind("cd ", 0) == 0) {
            std::string val = trim(args.substr(3));
            if (val.empty() || val == "0") { setGroupSetting(msg, "welcome_cooldown", ""); return i18n_.tr(loc, "welcome.cd_off"); }
            int sec = 0; try { sec = std::stoi(val); } catch (...) { return i18n_.tr(loc, "welcome.bad_value"); }
            int globalMin = scoped_settings::resolveSection(
                cfg_.getAll(), "events", msg.platform, msg.adapterId).value("welcome_min_cooldown", 0);
            if (sec < globalMin) return i18n_.tr(loc, "welcome.below_min", {{"min", std::to_string(globalMin)}});
            if (sec > 3600) return i18n_.tr(loc, "welcome.bad_range");
            setGroupSetting(msg, "welcome_cooldown", std::to_string(sec));
            return i18n_.tr(loc, "welcome.cd_set", {{"sec", std::to_string(sec)}});
        }

        if (la == "off" || la == "clr") { setGroupSetting(msg, "welcome", ""); return i18n_.tr(loc, "welcome.off"); }
        setGroupSetting(msg, "welcome", a);
        return i18n_.tr(loc, "welcome.set", {{"text", a}});
    }

    // ─── .lang 切换回复语言（按群 / 按私聊用户） ─────────────
    // `.lang`           → 显示当前语言 + 用法
    // `.lang 简体|繁體|en` → 设置本群（私聊则本人）的回复语言
    // `.lang clr`       → 清除覆盖，回到平台/全局默认
    // 显示名走 _meta.name → 本包 lang.name → 语言码（自定义语言没配 lang.name
    // 时不会误落回默认语言的名字）。
    std::string langName(Locale l) const { return i18n_.localeDisplayName(l); }

    // Map free-form user input to a locale; std::nullopt if unrecognized.
    static std::optional<Locale> parseLocaleInput(const std::string& raw) {
        std::string s = toLower(trim(raw));
        if (s == "zh-hans" || s == "zh-cn" || s == "zh_cn" || s == "cn" || s == "hans" ||
            s == "简体" || s == "簡體" || s == "简中" || s == "簡中" ||
            s == "简体中文" || s == "簡體中文" || s == "简" || s == "簡")
            return Locale::kZhHans;
        if (s == "zh-hant" || s == "zh-tw" || s == "zh_tw" || s == "zh-hk" || s == "tw" || s == "hant" ||
            s == "繁體" || s == "繁体" || s == "繁中" ||
            s == "繁體中文" || s == "繁体中文" || s == "繁")
            return Locale::kZhHant;
        if (s == "en" || s.rfind("en-", 0) == 0 || s.rfind("en_", 0) == 0 ||
            s == "english" || s == "英文" || s == "英语" || s == "英語")
            return Locale::kEn;
        // Japanese
        if (s == "ja" || s.rfind("ja-", 0) == 0 || s.rfind("ja_", 0) == 0 ||
            s == "japanese" || s == "日本語" || s == "日文" || s == "日语" || s == "日語")
            return Locale::kJa;
        return std::nullopt;
    }

    std::string handleLang(Locale loc, const std::string& args, const Message& msg) {
        const bool priv = (msg.type == MessageType::kPrivate);
        const std::string scope   = priv ? "user" : "group";
        const std::string scopeKey = msg.platform + ":" + (priv ? msg.senderId : msg.targetId);

        std::string a = trim(args), la = toLower(a);
        if (a.empty() || la == "show") {
            // 设了 AI 翻译语言 → 显示它（基础语言链仍在，翻译发送前才发生）。
            std::string ai = aiLangFor(msg);
            if (!ai.empty()) return i18n_.tr(loc, "lang.current_ai", {{"lang", ai}});
            // Current effective locale (`loc` is what the resolver already chose).
            bool overridden = resolver_.getOverride(scope, scopeKey).has_value();
            return i18n_.tr(loc, overridden ? "lang.current" : "lang.current_default",
                            {{"lang", langName(loc)}});
        }
        // 群回复语言的变更限 群管理/群主/邀请人/骰主（私聊改自己不受限）。
        if (!priv && !senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        if (la == "clr" || la == "off" || la == "default" || la == "reset") {
            resolver_.clearOverride(scope, scopeKey);
            setAiLang(msg, "");                    // 一并清除 AI 翻译语言
            Locale now = resolver_.resolve(msg);   // reverted default
            return i18n_.tr(now, "lang.cleared", {{"lang", langName(now)}});
        }
        auto target = parseLocaleInput(a);
        // 内置别名没匹配到 → 查自定义翻译文件声明的 _meta.keywords（如 ko/韩语/한국어）。
        if (!target) target = i18n_.localeForKeyword(a);
        // 仍没匹配到 → 查骰主定义的 AI 翻译语言（无 i18n 文件，发送前大模型翻译）。
        if (!target) {
            std::string ai = aitrans::matchLang(cfg_, a);
            if (!ai.empty()) {
                setAiLang(msg, ai);
                return i18n_.tr(loc, priv ? "lang.ai_set_user" : "lang.ai_set", {{"lang", ai}});
            }
        }
        if (!target) return i18n_.tr(loc, "lang.usage", {{"lang", langName(loc)}});
        resolver_.setOverride(scope, scopeKey, *target);
        setAiLang(msg, "");                        // 切到真实语言时清除 AI 翻译语言
        // Reply in the NEW language so the confirmation is in what they picked.
        return i18n_.tr(*target, priv ? "lang.set_user" : "lang.set", {{"lang", langName(*target)}});
    }

    // ─── 阶段三：AI 翻译语言（.lang 切自定义语言，发送前大模型翻译）────
public:
    /// 本会话（群/私聊用户）设置的 AI 翻译目标语言显示名；未设置返回空。
    std::string aiLangFor(const Message& msg) {
        return msg.type == MessageType::kPrivate ? getUserSetting(msg, "aiLang")
                                                 : getGroupSetting(msg, "aiLang");
    }
    void setAiLang(const Message& msg, const std::string& name) {
        if (msg.type == MessageType::kPrivate) {
            if (name.empty()) clearUserSetting(msg, "aiLang");
            else setUserSetting(msg, "aiLang", name);
        } else {
            setGroupSetting(msg, "aiLang", name);   // 空值即视为未设置
        }
    }
private:

    // 词指令入口 → 完整团务实现（tryHandleGame）。旧的占位雏形已移除。
    std::string handleGame(Locale loc, const std::string& args, const Message& msg) {
        auto r = tryHandleGame(loc, msg, args.empty() ? std::string("game") : "game " + args);
        return r ? *r : i18n_.tr(loc, "help.topic.game");
    }

    // ─── .log 跑团记录（消息转录） ───────────────────────────

    /// 平台缩写（日志文件名前缀）：onebot_v11→q、discord→d、kook→k。
    static std::string platformAbbrev(const std::string& platform) {
        if (platform == "onebot_v11" || platform == "milky" || platform == "qq" || platform == "onebot") return "q";
        if (platform == "discord") return "d";
        if (platform == "kook") return "k";
        return platform.empty() ? "x" : std::string(1, platform[0]);
    }
    /// 清掉文件名非法字符（保留中文）。空则回退 "log"。
    static std::string sanitizeFileName(const std::string& s) {
        std::string r; r.reserve(s.size());
        for (char c : s) {
            unsigned char u = static_cast<unsigned char>(c);
            if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' ||
                c == '"' || c == '<' || c == '>' || c == '|' || u < 0x20) r += '_';
            else r += c;
        }
        return r.empty() ? std::string("log") : r;
    }
    /// 日志文件名：`<平台>_<群号>_<日志名>.txt`，如 q_114514_无尽食欲.txt。
    std::string logFileName(const Message& msg, const std::string& logName,
                            const std::string& ext = "txt") const {
        return platformAbbrev(msg.platform) + "_" + msg.targetId + "_" + sanitizeFileName(logName) + "." + ext;
    }

    /// Render the just-ended log, upload it to the log site, and (on success)
    /// post the share URL (+ optionally the transcript file to the group's files).
    /// 群文件格式可由群管 .log type txt|html 设置（日志站收自己的协议格式）。
    /// 上传协议默认 DiceNext 专属 zstd JSON（config dice/logsite_format=seal 走 SealDice V1、legacy 走旧多段 txt POST）；
    /// 目标非官方站时回覆附加提示。@p sendFile=false 仅取链接（.log get / masterget）。
    void publishClosedLog(const Message& msg, int logId) {
        bool handled = false;
        try { handled = legacyLogEndHook_ && legacyLogEndHook_(msg, logId); }
        catch (const std::exception& error) { DICE_LOG_ERROR("LogEnd 钩子执行失败，日志已结束，将使用默认上传：{}", error.what()); }
        catch (...) { DICE_LOG_ERROR("LogEnd 钩子执行失败，日志已结束，将使用默认上传。"); }
        if (!handled) shareLog(msg, logId);
    }
    void shareLog(const Message& msg, int logId, bool sendFile = true) {
        auto* st = db_.getLogStorage();
        if (!st) return;
        std::string txt = logsvc::renderSealdice(db_, logId, &cfg_);   // 图片→稳定图床 URL
        const std::string liveLink = liveLogs_ ? liveLogs_->link(logId) : std::string();
        if (txt.empty() && liveLink.empty()) return;
        std::string logName = "log" + std::to_string(logId);
        std::string logGroup = msg.targetId;
        try {
            auto r = st->get<GameLogRow>(logId);
            if (!r.name.empty()) logName = r.name;
            if (!r.groupId.empty()) logGroup = r.groupId;   // masterget：日志属于别的群
        } catch (...) {}
        // 群文件内容按本群设置的格式渲染（html=自包含网页含内嵌图）。
        std::string fileBody, fileName, path;
        if (sendFile && !txt.empty()) {
            const bool asHtml = getGroupSetting(msg, "logUploadType") == "html";
            fileBody = txt;
            if (asHtml) {
                std::string h = logsvc::renderHtml(db_, logId);
                if (!h.empty()) fileBody = std::move(h);
            }
            fileName = logFileName(msg, logName,
                (asHtml && fileBody != txt) ? "html" : "txt");   // q_<群号>_<日志名>.<ext>
            // Write a local copy so the platform client can attach it as a group file.
            try {
                std::filesystem::create_directories("data/logs");
                path = u8str(std::filesystem::absolute(std::filesystem::path("data/logs") / fileName));
                std::ofstream f(path, std::ios::binary); f << fileBody;
            } catch (...) { path.clear(); }
        }

        const std::string url = logsvc::uploadUrl(cfg_);
        const bool official = (url == logsvc::kOfficialLogsite);
        const Locale loc = localeForGroup(msg);
        const std::string adapterId = msg.adapterId, groupId = msg.targetId;
        auto onDone = [this, loc, adapterId, groupId, path, fileBody, fileName, sendFile, official](
                          bool success, std::string res) {
            auto a = adapters_.getAdapter(adapterId);
            if (!a) return;
            if (success) {
                std::string out = i18n_.tr(loc, "log.uploaded", {{"url", res}});
                // 对齐海豹：自定义日志站时提示用户注意（并非官方站点）。
                if (!official) out += "\n" + i18n_.tr(loc, "log.unofficial_site");
                a->sendGroupMessage(groupId, out);
            } else {
                a->sendGroupMessage(groupId, i18n_.tr(loc, "log.upload_failed", {{"error", res}}));
            }
            // The transcript is rendered locally, so the group still gets the
            // file when the log site cannot be reached. Pass the raw content
            // (sent as base64://) so a remote OneBot needn't read our local
            // path; keep the on-disk copy as fallback.
            if (sendFile && !fileBody.empty()) a->uploadGroupFile(groupId, fileName, fileBody, path);
        };
        if (!liveLink.empty()) {
            if (auto adapter = adapters_.getAdapter(adapterId)) {
                adapter->sendGroupMessage(groupId, liveLink);
                if (sendFile && !fileBody.empty()) adapter->uploadGroupFile(groupId, fileName, fileBody, path);
            }
            return;
        }
        std::string fmt = logsvc::uploadFormat(cfg_);
        if (fmt == "legacy") {
            // 旧自建端点协议：POST 多段 txt，uniform_id 须每次唯一（<gid>:<ts>）。
            logsvc::upload(url, logName, logsvc::makeUniformId(logGroup), txt, std::move(onDone));
        } else if (fmt == "seal_v105") {
            // SealDice V105：PUT Parquet(zstd) 列式文件。
            logsvc::uploadSealV105(url, logName, logGroup,
                logsvc::renderSealParquet(db_, logId, &cfg_, msg.selfId), std::move(onDone));
        } else if (fmt == "dicenext") {
            // DiceNext 专属：PUT zstd 压缩的 items JSON（轻量，配套自建日志站/染色器）。
            logsvc::uploadDiceNext(url, logName, logGroup,
                logsvc::renderDiceNextData(db_, logId, &cfg_, msg.selfId), std::move(onDone));
        } else {
            // SealDice V1 协议（默认）：PUT zlib 压缩 items JSON，标准 UniformID。
            logsvc::uploadSeal(url, logName, logGroup,
                logsvc::renderSealItems(db_, logId, &cfg_, msg.selfId), std::move(onDone));
        }
    }

    int activeLogId(const Message& msg) const {
        std::string v = getGroupSetting(msg, "activeLog");
        if (v.empty()) return 0;
        try { return std::stoi(v); } catch (...) { return 0; }
    }

    std::string sessionReply(Locale loc, const std::string& key, int id, const std::string& title,
                             int count = -1) {
        const auto* spec = log_reply::find(key);
        if (!spec) return i18n_.tr(loc, key);
        if (count < 0) count = static_cast<int>(db_.getLogStorage()->count<GameLogMessageRow>(
            sqlite_orm::where(sqlite_orm::c(&GameLogMessageRow::logId) == id)));
        auto values = log_reply::args(*spec, id, title, count);
        if (key == "log.paused_status") values["date"] = lastLogDate(id);
        return i18n_.tr(loc, key, values);
    }

    /// Time of the last message recorded in a log, in the configured time zone; "-" if none.
    std::string lastLogDate(int logId, const char* format = "%Y-%m-%d") {
        auto* st = db_.getLogStorage();
        if (!st) return "-";
        try { namespace orm = sqlite_orm;
            auto rows = st->get_all<GameLogMessageRow>(
                orm::where(orm::c(&GameLogMessageRow::logId) == logId),
                orm::order_by(&GameLogMessageRow::id).desc(), orm::limit(1));
            if (!rows.empty()) {
                const auto time = utils::parseIsoUtcToEpoch(rows.front().createdAt);
                return time ? utils::formatTimeInTimezone(time, format) : rows.front().createdAt.substr(0, 10);
            }
        } catch (...) {}
        return "-";
    }

    // ── 跑团计时：挂在 .log 生命周期上累计每个记录的跑团时长 ──────────
    // 数据存 group_settings：logTimerTotal:<id>(累计秒) / logTimerStart:<id>(本次开始
    // 的 epoch，空=未在跑) / logTimerLastEnd:<id>(上次停止 epoch)；开关 logTimerOff=1。
    static long parseLongOr(const std::string& s, long d) { try { return s.empty() ? d : std::stol(s); } catch (...) { return d; } }
    static long nowEpoch() { return (long)std::time(nullptr); }
    bool timerEnabled(const Message& msg) const { return getGroupSetting(msg, "logTimerOff") != "1"; }
    std::string fmtDuration(Locale loc, long secs) const {
        if (secs < 0) secs = 0;
        long h = secs / 3600, m = (secs % 3600) / 60, s = secs % 60;
        std::string out; char b[32];
        if (h > 0) { snprintf(b, sizeof b, "%ld", h); out += b; out += i18n_.tr(loc, "log.timer.unit_h"); }
        if (h > 0 || m > 0) { snprintf(b, sizeof b, "%ld", m); out += b; out += i18n_.tr(loc, "log.timer.unit_m"); }
        snprintf(b, sizeof b, "%ld", s); out += b; out += i18n_.tr(loc, "log.timer.unit_s");
        return out;
    }
    void timerStart(const Message& msg, int id) {   // idempotent：已在跑则不动
        if (id <= 0 || !timerEnabled(msg)) return;
        std::string k = "logTimerStart:" + std::to_string(id);
        if (getGroupSetting(msg, k).empty()) setGroupSetting(msg, k, std::to_string(nowEpoch()));
    }
    long timerStop(const Message& msg, int id) {    // 累加本次到 total；返回本次秒数(-1=没在跑)
        if (id <= 0) return -1;
        std::string k = "logTimerStart:" + std::to_string(id), sv = getGroupSetting(msg, k);
        if (sv.empty()) return -1;
        long cur = nowEpoch() - parseLongOr(sv, 0); if (cur < 0) cur = 0;
        long total = parseLongOr(getGroupSetting(msg, "logTimerTotal:" + std::to_string(id)), 0) + cur;
        setGroupSetting(msg, "logTimerTotal:" + std::to_string(id), std::to_string(total));
        setGroupSetting(msg, k, "");
        setGroupSetting(msg, "logTimerLastEnd:" + std::to_string(id), std::to_string(nowEpoch()));
        return cur;
    }
    long timerTotal(const Message& msg, int id) const {   // 含进行中本次
        long t = parseLongOr(getGroupSetting(msg, "logTimerTotal:" + std::to_string(id)), 0);
        std::string sv = getGroupSetting(msg, "logTimerStart:" + std::to_string(id));
        if (!sv.empty()) { long c = nowEpoch() - parseLongOr(sv, 0); if (c > 0) t += c; }
        return t;
    }
    // 计时后缀：开始/继续 → 追加到 .log new/on 回复；停止 → 追加到 .log off/end 回复。
    std::string timerSuffixStart(Locale loc, const Message& msg, int id, bool fresh) {
        if (!timerEnabled(msg)) return "";
        timerStart(msg, id);
        if (fresh) return "\n" + i18n_.tr(loc, "log.timer.started");
        return "\n" + i18n_.tr(loc, "log.timer.resumed", {{"total", fmtDuration(loc, timerTotal(msg, id))}});
    }
    std::string timerSuffixStop(Locale loc, const Message& msg, int id) {
        if (!timerEnabled(msg)) return "";
        long cur = timerStop(msg, id);
        if (cur < 0) return "";   // 没在计时（如计时开关后建的记录）
        return "\n" + i18n_.tr(loc, "log.timer.stopped",
            {{"current", fmtDuration(loc, cur)}, {"total", fmtDuration(loc, timerTotal(msg, id))}});
    }

    /// .log stat 的检定统计。@p logName 是玩家写的日志名，空表示最近一份。
    std::string logRollStats(Locale loc, const Message& msg, const std::vector<std::string>& infos,
                             const std::string& logName, bool everyone) const {
        auto characters = log_roll_stats::collect(infos,
            [](const std::string& skill) { return CharacterCardStore::canonical(skill); });
        if (characters.empty()) return i18n_.tr(loc, "log.stat_no_rolls");
        const std::string self = displayNameRaw(msg);
        if (!everyone) std::erase_if(characters, [&](const auto& c) { return c.name != self; });
        const std::string more = i18n_.tr(loc, "log.stat_all_hint",
            {{"command", ".log stat " + (logName.empty() ? std::string() : logName + " ") + "--all"}});
        if (characters.empty())
            return i18n_.tr(loc, "log.stat_no_self", {{"pc", nickWrap(self)}}) + "\n" + more;

        std::string out;
        for (const auto& c : characters) {
            if (!out.empty()) out += "\n\n";
            out += nickWrap(c.name);
            if (c.checks() > 0)
                out += "\n" + i18n_.tr(loc, "log.stat_checks", {{"checks", std::to_string(c.checks())},
                    {"success", std::to_string(c.success)}, {"critical", std::to_string(c.critical)},
                    {"failure", std::to_string(c.failure)}, {"fumble", std::to_string(c.fumble)}, {"rate", c.rate()}});
            const auto list = [&](int log_roll_stats::Skill::*count) {
                auto skills = c.skills;
                std::stable_sort(skills.begin(), skills.end(), [&](const auto& a, const auto& b) { return a.*count > b.*count; });
                std::string text;
                for (const auto& skill : skills)
                    if (skill.*count > 0) text += (text.empty() ? "" : " ") + skill.name + "×" + std::to_string(skill.*count);
                return text;
            };
            if (const auto text = list(&log_roll_stats::Skill::success); !text.empty())
                out += "\n" + i18n_.tr(loc, "log.stat_success", {{"skills", text}});
            if (const auto text = list(&log_roll_stats::Skill::failure); !text.empty())
                out += "\n" + i18n_.tr(loc, "log.stat_failure", {{"skills", text}});
            if (c.sanBefore && c.sanAfter)
                out += "\n" + i18n_.tr(loc, "log.stat_san", {{"from", std::to_string(*c.sanBefore)}, {"to", std::to_string(*c.sanAfter)}});
            if (c.rolls > 0) out += "\n" + i18n_.tr(loc, "log.stat_rolls", {{"count", std::to_string(c.rolls)}});
            std::string growth;
            if (c.name == self)
                for (const auto& skill : c.skills)
                    if (skill.success > 0 && log_roll_stats::canGrow(skill.name)) growth += (growth.empty() ? "" : "|") + skill.name;
            if (!growth.empty()) out += "\n" + i18n_.tr(loc, "log.stat_growth", {{"command", ".en " + growth}});
        }
        return everyone ? out : out + "\n\n" + more;
    }

    std::string handleLog(Locale loc, const std::string& input, const Message& msg) {
        if (!groupFeatureEnabled(msg, "log")) return "";
        if (msg.type == MessageType::kPrivate)
            return i18n_.tr(loc, "log.group_only");
        auto* st = db_.getLogStorage();   // game_logs / game_log_messages live in logs.db
        if (!st) return i18n_.tr(loc, "log.usage");
        namespace orm = sqlite_orm;

        const std::string args = command_spacing::subcommand(input,
            {"new", "on", "get", "del", "rm", "stat", "export", "fork"});
        // first token = subcommand, remainder = optional name
        std::string sub = args, name;
        if (auto sp = args.find(' '); sp != std::string::npos) {
            sub = args.substr(0, sp); name = trim(args.substr(sp + 1));
        }
        sub = toLower(trim(sub));
        int active = activeLogId(msg);

        // A log can have been renamed in the panel. Resolve the actual row
        // before clearing its active ID, including when ending a paused log.
        auto currentTitle = [&]() {
            try { return st->get<GameLogRow>(active).name; }
            catch (...) { return getGroupSetting(msg, "activeLogName"); }
        };
        auto changeStatus = [&](int id, int status) {
            auto row = st->get<GameLogRow>(id);
            row.status = status;
            st->update(row);
            return row.name;
        };
        try {
            if (sub == "live" || sub == "fork") {
                if (!liveLogs_) return "实时云日志服务未启用。";
                if (active > 0) {
                    if (sub == "fork") return "本群正在记录日志，请先用 .log off 暂停或 .log end 结束，再续写另一份日志。";
                    auto link = liveLogs_->link(active);
                    return link.empty() ? "本群正在记录本地日志，请先结束当前日志。" : link;
                }
                if (!isMaster(msg) && !senderIsGroupAdmin(msg))
                    return "请由骰主或群管理开启实时云日志。";
                int id = 0;
                const auto result = sub == "fork" ? liveLogs_->fork(msg, name, id)
                                                  : liveLogs_->start(msg, name, id);
                if (!id) return result;
                setGroupSetting(msg, "activeLog", std::to_string(id));
                setGroupSetting(msg, "activeLogName", st->get<GameLogRow>(id).name);
                return result + timerSuffixStart(loc, msg, id, true);
            }
            if (sub == "new") {
                // Refuse to start a new log while one is already running — tell the
                // user which one is active so they can .log end it first.
                if (active > 0) {
                    return sessionReply(loc, "log.exists", active, currentTitle());
                }
                GameLogRow row;
                row.groupId = msg.targetId;
                row.gmId = msg.senderId;
                row.name = name;
                row.players = name.empty() ? "[]" : ("[\"" + name + "\"]");
                // 跨群团务下，日志仍按群独立存储，但记下所属团以供 WebUI 聚合/跨团导出。
                {
                    std::string code = gGet(msg, "__code"), gameName = gGet(msg, "__name");
                    row.customRules = code.empty() ? "{}" : nlohmann::json{{"gameCode", code}, {"gameName", gameName}}.dump();
                }
                row.status = 0;
                row.createdAt = nowIso();
                int id = st->insert(row);
                std::string logName = name.empty() ? "log" + std::to_string(id) : name;
                if (name.empty()) { try { auto r = st->get<GameLogRow>(id); r.name = logName; st->update(r); } catch (...) {} }
                setGroupSetting(msg, "activeLog", std::to_string(id));
                setGroupSetting(msg, "activeLogName", logName);
                return sessionReply(loc, "log.new", id, logName, 0) + timerSuffixStart(loc, msg, id, true);
            }
            if (sub == "list") {
                auto all = st->get_all<GameLogRow>(
                    orm::where(orm::c(&GameLogRow::groupId) == msg.targetId),
                    orm::order_by(&GameLogRow::id).desc());   // 最近的在前
                int total = (int)all.size();
                if (total == 0) return i18n_.tr(loc, "log.list_empty");
                const int per = 5;
                int pages = (total + per - 1) / per;
                int page = 1;
                { std::string p = trim(name); if (isAllDigits(p) && !p.empty()) page = parseIntOr(p, 1); }
                if (page < 1) page = 1; if (page > pages) page = pages;
                int from = (page - 1) * per, to = from + per; if (to > total) to = total;
                std::ostringstream body;
                for (int i = from; i < to; ++i) {
                    const auto& g = all[i];
                    std::string nm = g.name.empty() ? ("log" + std::to_string(g.id)) : g.name;
                    const char* stateKey = g.status == 0 ? "log.state_running"
                        : g.status == 1 ? "log.state_paused" : "log.state_ended";
                    body << i18n_.tr(loc, "log.list_item",
                        {{"id", std::to_string(g.id)}, {"name", nm}, {"date", lastLogDate(g.id)},
                         {"state", i18n_.tr(loc, stateKey)}});
                    if (i < to - 1) body << "\n";
                }
                std::string more = (page < pages)
                    ? i18n_.tr(loc, "log.list_more", {{"page", std::to_string(page + 1)}}) : "";
                return i18n_.tr(loc, "log.list", {{"total", std::to_string(total)},
                    {"from", std::to_string(from + 1)}, {"to", std::to_string(to)},
                    {"list", body.str()}, {"more", more}});
            }
            if (sub == "on") {
                if (active > 0) {
                    return sessionReply(loc, "log.already_on", active, currentTitle());
                }
                std::vector<GameLogRow> rows;
                if (!name.empty()) {
                    rows = st->get_all<GameLogRow>(
                        orm::where(orm::c(&GameLogRow::groupId) == msg.targetId
                            and orm::c(&GameLogRow::name) == name
                            and orm::c(&GameLogRow::status) == 1),
                        orm::order_by(&GameLogRow::id).desc(), orm::limit(1));
                } else {
                    rows = st->get_all<GameLogRow>(
                        orm::where(orm::c(&GameLogRow::groupId) == msg.targetId
                            and orm::c(&GameLogRow::status) == 1),
                        orm::order_by(&GameLogRow::id).desc(), orm::limit(1));
                }
                if (rows.empty()) {
                    // 没有任何历史日志时，.log on 直接当作新建一个（原版/用户预期：
                    // 不必先 .log new 才能开始记录），自动起名 logN 并入库。
                    auto any = st->get_all<GameLogRow>(
                        orm::where(orm::c(&GameLogRow::groupId) == msg.targetId), orm::limit(1));
                    if (!any.empty()) {
                        return name.empty() ? i18n_.tr(loc, "log.no_paused")
                                            : i18n_.tr(loc, "log.not_found", {{"name", name}});
                    }
                    GameLogRow nr;
                    nr.groupId = msg.targetId; nr.gmId = msg.senderId;
                    nr.players = "[]"; nr.status = 0;
                    {
                        std::string code = gGet(msg, "__code"), gameName = gGet(msg, "__name");
                        nr.customRules = code.empty() ? "{}" : nlohmann::json{{"gameCode", code}, {"gameName", gameName}}.dump();
                    }
                    nr.createdAt = nowIso();
                    int id = st->insert(nr);
                    std::string logName = "log" + std::to_string(id);
                    try { auto r = st->get<GameLogRow>(id); r.name = logName; st->update(r); } catch (...) {}
                    setGroupSetting(msg, "activeLog", std::to_string(id));
                    setGroupSetting(msg, "activeLogName", logName);
                    return sessionReply(loc, "log.new", id, logName, 0) + timerSuffixStart(loc, msg, id, true);
                }
                auto r = rows.front();
                if (liveLogs_ && !liveLogs_->belongsTo(r.id,msg.adapterId)) return "这份云日志属于另一适配器。";
                r.status = 0; st->update(r);
                setGroupSetting(msg, "activeLog", std::to_string(r.id));
                std::string resumedName = r.name.empty() ? ("log" + std::to_string(r.id)) : r.name;
                setGroupSetting(msg, "activeLogName", resumedName);
                std::string timerSuf = timerSuffixStart(loc, msg, r.id, false);   // 继续计时
                // Resuming a paused log: quote the previous .log off message and
                // say "paused here, recording resumed". Falls back to the plain
                // reply if we never recorded an off message (e.g. fresh .log on).
                std::string offId = getGroupSetting(msg, "lastLogOffMsgId");
                if (!offId.empty()) {
                    quoteOverride_ = offId;
                    setGroupSetting(msg, "lastLogOffMsgId", "");
                    return sessionReply(loc, "log.resumed", r.id, resumedName) + timerSuf;
                }
                return sessionReply(loc, "log.on", r.id, resumedName) + timerSuf;
            }
            // 名称、`#编号` 或编号都可以指定本群的日志；没有写时取正在记录的或最近一份。
            const auto locate = [&](std::string wanted) {
                wanted = trim(wanted);
                if (wanted.empty() && active > 0) return active;
                auto rows = st->get_all<GameLogRow>(orm::where(orm::c(&GameLogRow::groupId) == msg.targetId), orm::order_by(&GameLogRow::id).desc());
                if (wanted.empty()) return rows.empty() ? 0 : rows.front().id;
                for (const auto& row : rows) if (row.name == wanted) return row.id;
                const auto number = wanted[0] == '#' ? wanted.substr(1) : wanted;
                if (isAllDigits(number)) for (const auto& row : rows) if (std::to_string(row.id) == number) return row.id;
                return 0;
            };
            // .log set <名称>：换成另一份日志继续记录，原来那份暂停。
            if (sub == "set") {
                if (name.empty()) return i18n_.tr(loc, "log.usage");
                const int id = locate(name);
                if (id <= 0) return i18n_.tr(loc, "log.not_found", {{"name", name}});
                if (id == active) return sessionReply(loc, "log.already_on", active, currentTitle());
                if (liveLogs_ && !liveLogs_->belongsTo(id, msg.adapterId)) return "这份云日志属于另一适配器。";
                std::string before;
                if (active > 0) before = sessionReply(loc, "log.switched", active, changeStatus(active, 1)) + timerSuffixStop(loc, msg, active) + "\n";
                const auto title = changeStatus(id, 0);
                setGroupSetting(msg, "activeLog", std::to_string(id));
                setGroupSetting(msg, "activeLogName", title);
                setGroupSetting(msg, "lastLogOffMsgId", "");
                return before + sessionReply(loc, "log.on", id, title) + timerSuffixStart(loc, msg, id, false);
            }
            if (sub == "info") {
                const int id = locate(name);
                if (id <= 0) return i18n_.tr(loc, name.empty() ? "log.list_empty" : "log.not_found", {{"name", name}});
                const auto row = st->get<GameLogRow>(id);
                auto players = st->select(orm::distinct(&GameLogMessageRow::userId), orm::where(orm::c(&GameLogMessageRow::logId) == id));
                std::erase_if(players, [&](const std::string& user) { return user.empty() || user == msg.selfId; });
                return i18n_.tr(loc, "log.info", {{"id", std::to_string(id)}, {"name", row.name},
                    {"state", i18n_.tr(loc, row.status == 0 ? "log.state_running" : row.status == 1 ? "log.state_paused" : "log.state_ended")},
                    {"count", std::to_string(st->count<GameLogMessageRow>(orm::where(orm::c(&GameLogMessageRow::logId) == id)))},
                    {"players", std::to_string(players.size())}, {"created", logsvc::slashTime(row.createdAt)}, {"date", lastLogDate(id, "%Y/%m/%d %H:%M:%S")},
                    {"total", fmtDuration(loc, timerTotal(msg, id))}});
            }
            // .log rename 新名称 / .log rename 旧名称 新名称
            if (sub == "rename") {
                const auto [first, second] = splitCommand(name);
                const int id = second.empty() ? locate("") : locate(first);
                const std::string renamed = second.empty() ? first : second;
                if (renamed.empty()) return i18n_.tr(loc, "log.rename_usage");
                if (id <= 0) return i18n_.tr(loc, second.empty() ? "log.list_empty" : "log.not_found", {{"name", first}});
                if (!st->get_all<GameLogRow>(orm::where(orm::c(&GameLogRow::groupId) == msg.targetId and orm::c(&GameLogRow::name) == renamed), orm::limit(1)).empty())
                    return i18n_.tr(loc, "log.name_exists", {{"name", renamed}});
                auto row = st->get<GameLogRow>(id);
                const std::string old = row.name;
                row.name = renamed;
                st->update(row);
                if (id == active) setGroupSetting(msg, "activeLogName", renamed);
                return i18n_.tr(loc, "log.renamed", {{"old", old}, {"name", renamed}});
            }
            // .log temp：上传目前为止的内容，记录继续。
            if (sub == "temp") {
                const int id = locate(name);
                if (id <= 0) return i18n_.tr(loc, name.empty() ? "log.list_empty" : "log.not_found", {{"name", name}});
                shareLog(msg, id, false);
                return i18n_.tr(loc, "log.getting");
            }
            if (sub == "off") {
                if (active <= 0) return i18n_.tr(loc, "log.not_recording");
                const auto logTitle = changeStatus(active, 1);
                setGroupSetting(msg, "activeLog", "");
                // Remember THIS .log off message so the next .log on can quote it.
                setGroupSetting(msg, "lastLogOffMsgId", msg.id);
                int cnt = (int)st->count<GameLogMessageRow>(orm::where(orm::c(&GameLogMessageRow::logId) == active));
                return sessionReply(loc, "log.off", active, logTitle, cnt) + timerSuffixStop(loc, msg, active);
            }
            if (sub == "end") {
                // .log end works even when paused (off): end the active log if any,
                // otherwise the most recent not-yet-ended log for this group.
                int target = active;
                if (target <= 0) {
                    auto rows = st->get_all<GameLogRow>(
                        orm::where(orm::c(&GameLogRow::groupId) == msg.targetId
                                   and orm::c(&GameLogRow::status) != 2),
                        orm::order_by(&GameLogRow::id).desc(), orm::limit(1));
                    if (rows.empty()) return i18n_.tr(loc, "log.not_recording");
                    target = rows.front().id;
                }
                if (liveLogs_ && !liveLogs_->belongsTo(target,msg.adapterId)) return "这份云日志属于另一适配器。";
                const auto logTitle = changeStatus(target, 2);
                std::string timerSuf = timerSuffixStop(loc, msg, target);   // 结算计时
                setGroupSetting(msg, "activeLog", "");
                setGroupSetting(msg, "activeLogName", "");
                int cnt = (int)st->count<GameLogMessageRow>(orm::where(orm::c(&GameLogMessageRow::logId) == target));
                // Closing/bookkeeping always happens first. A trusted LogEnd hook
                // may take over publication, but cannot keep the log open.
                publishClosedLog(msg, target);
                return sessionReply(loc, "log.ended", target, logTitle, cnt) + timerSuf;
            }
            // .log type [txt|html] —— 群管设置 .log end 上传到群文件的格式
            //（html=自包含网页含内嵌图片；日志站始终收 txt）。无参查看当前格式。
            if (sub == "type") {
                std::string a2 = toLower(trim(name));
                if (a2.empty()) {
                    std::string cur = getGroupSetting(msg, "logUploadType");
                    if (cur.empty()) cur = "txt";
                    return i18n_.tr(loc, "log.type_show", {{"type", cur}});
                }
                if (a2 != "txt" && a2 != "html") return i18n_.tr(loc, "log.type_usage");
                if (groupTrustOf(msg) < 0) return i18n_.tr(loc, "gate.no_perm");   // 群管/信任以上
                setGroupSetting(msg, "logUploadType", a2);
                return i18n_.tr(loc, "log.type_set", {{"type", a2}});
            }
            // ── 海豹对齐子指令（halt/get/del/stat/export/masterget）────────
            // 按名称找某群日志（空名=最近一份）。返回 0=没有。
            auto findLog = [&](const std::string& gid, const std::string& nm) -> int {
                if (!nm.empty()) {
                    auto rows = st->get_all<GameLogRow>(
                        orm::where(orm::c(&GameLogRow::groupId) == gid
                                   and orm::c(&GameLogRow::name) == nm),
                        orm::order_by(&GameLogRow::id).desc(), orm::limit(1));
                    if (rows.empty() && gid == msg.targetId) return locate(nm);   // #编号
                    return rows.empty() ? 0 : rows.front().id;
                }
                auto rows = st->get_all<GameLogRow>(
                    orm::where(orm::c(&GameLogRow::groupId) == gid),
                    orm::order_by(&GameLogRow::id).desc(), orm::limit(1));
                return rows.empty() ? 0 : rows.front().id;
            };
            // .log halt：强行结束当前记录，不上传（海豹）。
            if (sub == "halt") {
                if (active <= 0) return i18n_.tr(loc, "log.not_recording");
                const auto logTitle = changeStatus(active, 2);
                std::string timerSuf = timerSuffixStop(loc, msg, active);
                setGroupSetting(msg, "activeLog", "");
                setGroupSetting(msg, "activeLogName", "");
                return sessionReply(loc, "log.halted", active, logTitle) + timerSuf;
            }
            // .log get [名称]：重新上传并获取链接（不发群文件；海豹）。
            if (sub == "get") {
                int id = findLog(msg.targetId, trim(name));
                if (id <= 0) return i18n_.tr(loc, "log.not_found", {{"name", trim(name)}});
                shareLog(msg, id, false);
                return i18n_.tr(loc, "log.getting");
            }
            // .log del/rm <名称>：删除一份日志（连消息与缓存图；海豹）。
            if (sub == "del" || sub == "rm") {
                std::string nm = trim(name);
                if (nm.empty()) return i18n_.tr(loc, "log.del_usage");
                int id = findLog(msg.targetId, nm);
                if (id <= 0) return i18n_.tr(loc, "log.not_found", {{"name", nm}});
                if (id == active) { setGroupSetting(msg, "activeLog", ""); setGroupSetting(msg, "activeLogName", ""); }
                st->remove_all<GameLogMessageRow>(orm::where(orm::c(&GameLogMessageRow::logId) == id));
                st->remove_all<GameLogRow>(orm::where(orm::c(&GameLogRow::id) == id));
                try {   // 同步清缓存图 data/logs/images/log<id>_*
                    namespace fs = std::filesystem;
                    std::string prefix = "log" + std::to_string(id) + "_";
                    for (const auto& directory : {image_resources::cacheDirectory("log"), fs::path("data/logs/images")}) if (fs::exists(directory))
                        for (auto& e : fs::directory_iterator(directory))
                            if (e.is_regular_file()
                                && u8str(e.path().filename()).rfind(prefix, 0) == 0) {
                                std::error_code ec; fs::remove(e.path(), ec);
                            }
                } catch (...) {}
                return i18n_.tr(loc, "log.deleted", {{"name", nm}});
            }
            // .log stat [名称] [--all]：条数/时段/参与者摘要 + 自己（或全团）的检定统计。
            if (sub == "stat") {
                bool everyone = false;
                // 手机输入法常把 -- 变成破折号。
                for (const std::string flag : {"--all", "——all", "—all"}) {
                    const auto at = toLower(name).find(flag);
                    if (at == std::string::npos || (at > 0 && name[at - 1] != ' ')
                        || at + flag.size() != trim(name).size()) continue;
                    name = trim(name.substr(0, at)); everyone = true; break;
                }
                int id = findLog(msg.targetId, trim(name));
                if (id <= 0 && toLower(trim(name)) == "all") { name.clear(); everyone = true; id = findLog(msg.targetId, name); }
                if (id <= 0) return i18n_.tr(loc, "log.not_found", {{"name", trim(name)}});
                auto msgs = st->get_all<GameLogMessageRow>(
                    orm::where(orm::c(&GameLogMessageRow::logId) == id),
                    orm::order_by(&GameLogMessageRow::id).asc());
                if (msgs.empty()) return i18n_.tr(loc, "log.stat_empty");
                std::map<std::string, int> per;
                for (auto& m : msgs) per[m.sender]++;
                std::vector<std::pair<std::string, int>> v(per.begin(), per.end());
                std::sort(v.begin(), v.end(), [](auto& x, auto& y) { return x.second > y.second; });
                std::string tops;
                int shown = 0;
                for (auto& [who, n] : v) { if (shown++ >= 5) break; tops += "\n  " + who + " × " + std::to_string(n); }
                std::string nm; try { nm = st->get<GameLogRow>(id).name; } catch (...) {}
                if (nm.empty()) nm = "log" + std::to_string(id);
                std::vector<std::string> infos;
                for (auto& m : msgs) if (!m.commandInfo.empty()) infos.push_back(m.commandInfo);
                return i18n_.tr(loc, "log.stat", {{"name", nm},
                    {"count", std::to_string(msgs.size())},
                    {"players", std::to_string(per.size())},
                    {"from", logsvc::slashTime(msgs.front().createdAt)},
                    {"to", logsvc::slashTime(msgs.back().createdAt)},
                    {"tops", tops}}) + "\n\n" + logRollStats(loc, msg, infos, trim(name), everyone);
            }
            // .log export [名称]：直接把日志文件发到群文件，不上传日志站（海豹）。
            if (sub == "export") {
                int id = findLog(msg.targetId, trim(name));
                if (id <= 0) return i18n_.tr(loc, "log.not_found", {{"name", trim(name)}});
                std::string txt = logsvc::renderSealdice(db_, id, &cfg_);
                if (txt.empty()) return i18n_.tr(loc, "log.stat_empty");
                std::string nm; try { nm = st->get<GameLogRow>(id).name; } catch (...) {}
                if (nm.empty()) nm = "log" + std::to_string(id);
                const bool asHtml = getGroupSetting(msg, "logUploadType") == "html";
                std::string body = txt;
                if (asHtml) { std::string h = logsvc::renderHtml(db_, id); if (!h.empty()) body = std::move(h); }
                std::string fn = logFileName(msg, nm, (asHtml && body != txt) ? "html" : "txt");
                std::string p;
                try {
                    std::filesystem::create_directories("data/logs");
                    p = u8str(std::filesystem::absolute(std::filesystem::path("data/logs") / fn));
                    std::ofstream f(p, std::ios::binary); f << body;
                } catch (...) { p.clear(); }
                if (auto a = adapters_.getAdapter(msg.adapterId)) a->uploadGroupFile(msg.targetId, fn, body, p);
                return i18n_.tr(loc, "log.exported", {{"name", nm}});
            }
            // .log masterget <群号> [名称]：骰主取任意群日志的链接（海豹）。
            if (sub == "masterget") {
                if (!isMaster(msg)) return i18n_.tr(loc, "gate.not_master");
                std::istringstream iss(name);
                std::string gidArg, nmArg;
                iss >> gidArg; std::getline(iss, nmArg); nmArg = trim(nmArg);
                if (gidArg.empty()) return i18n_.tr(loc, "log.masterget_usage");
                int id = findLog(gidArg, nmArg);
                if (id <= 0) return i18n_.tr(loc, "log.not_found", {{"name", nmArg.empty() ? gidArg : nmArg}});
                shareLog(msg, id, false);   // 链接回到当前窗口
                return i18n_.tr(loc, "log.getting");
            }
            // .log timer on/off：本群跑团计时开关（无参显示状态）。
            if (sub == "timer") {
                std::string a = toLower(trim(name));
                if (a == "off") { setGroupSetting(msg, "logTimerOff", "1"); return i18n_.tr(loc, "log.timer.disabled_set"); }
                if (a == "on")  { setGroupSetting(msg, "logTimerOff", "");  return i18n_.tr(loc, "log.timer.enabled_set"); }
                return i18n_.tr(loc, timerEnabled(msg) ? "log.timer.state_on" : "log.timer.state_off");
            }
            // .log time / .log 时长：查看当前（或最近）记录的累计时长。
            if (sub == "time" || sub == "\xe6\x97\xb6\xe9\x95\xbf" || sub == "\xe8\xae\xa1\xe6\x97\xb6") {
                if (!timerEnabled(msg)) return i18n_.tr(loc, "log.timer.is_off");
                int id = active; std::string nm = getGroupSetting(msg, "activeLogName");
                if (id <= 0) {
                    auto rows = st->get_all<GameLogRow>(orm::where(orm::c(&GameLogRow::groupId) == msg.targetId),
                                                        orm::order_by(&GameLogRow::id).desc(), orm::limit(1));
                    if (rows.empty()) return i18n_.tr(loc, "log.timer.show_none");
                    id = rows.front().id; nm = rows.front().name;
                }
                if (nm.empty()) nm = "log" + std::to_string(id);
                std::string sv = getGroupSetting(msg, "logTimerStart:" + std::to_string(id));
                std::string running = sv.empty() ? "" :
                    i18n_.tr(loc, "log.timer.running", {{"current", fmtDuration(loc, nowEpoch() - parseLongOr(sv, 0))}});
                return i18n_.tr(loc, "log.timer.show",
                    {{"name", nm}, {"total", fmtDuration(loc, timerTotal(msg, id))}, {"running", running}});
            }
            // status / get / empty
            if (active <= 0) {
                auto paused = st->get_all<GameLogRow>(
                    orm::where(orm::c(&GameLogRow::groupId) == msg.targetId
                        and orm::c(&GameLogRow::status) == 1),
                    orm::order_by(&GameLogRow::id).desc(), orm::limit(1));
                if (!paused.empty()) {
                    const auto& g = paused.front();
                    return sessionReply(loc, "log.paused_status", g.id, g.name);
                }
                return i18n_.tr(loc, "log.idle");
            }
            return sessionReply(loc, "log.status", active, currentTitle());
        } catch (const std::exception&) {
            return i18n_.tr(loc, "log.usage");
        }
    }

public:
    /// Render a custom-reply template, substituting {variables}:
    ///   {nick}/{user}/{self}/{group}/{date}/{time}, {roll:EXPR} (dice total),
    ///   {draw:DECK}/{DECK}/{%DECK} (deck draw), {$N} (regex capture group N),
    ///   {a|b|c} (random).
    /// @p matchContent/@p type are used to extract regex capture groups.
    std::string renderReply(const Message& msg, const std::string& tmpl,
                            const std::string& matchContent, MatchType type, bool legacyReferences = false,
                            bool sealTemplate = false) {
        std::vector<std::string> groups;
        if (type == MatchType::kRegex) {
            try {
                // Use the same whole-message engine and limits as dispatch.
                groups = ReplyMatcher::regexMatch(msg.content, matchContent).groups;
            } catch (...) {}
        } else if (type == MatchType::kPrefix) {
            // Prefix match exposes everything after the prefix as the 1st (and only)
            // capture group {$1}; {$0} is the whole message (mirrors regex groups).
            groups.push_back(msg.content);
            if (msg.content.size() >= matchContent.size())
                groups.push_back(msg.content.substr(matchContent.size()));
            else
                groups.push_back("");
        }
        if (sealTemplate) return renderSealReply(msg, tmpl, groups);
        return renderReplyWithGroups(msg, tmpl, groups, legacyReferences);
    }

    /// Render using the exact captures already obtained during condition evaluation.
    /// Captured text is appended as data, never reparsed as a template.
    std::string renderReplyWithGroups(const Message& msg, const std::string& tmpl,
                                     const std::vector<std::string>& groups, bool legacyReferences = false) {
        I18n::TemplateContextScope templateScope(
            [&](const std::string& key) { return templateContextValue(msg, key); },
            [&](const std::string& key) { return templateContextLength(msg, key); });
        // Pre-process legacy variable aliases ({pc}→{nick}, {char}→{nick}, etc.)
        // so that original-Dice! flavor texts work with DiceNext's variable system.
        std::string processed = applyLegacyVarAliases(tmpl);
        CardDeck::ReferenceContext deckReferences;
        safe_template::Budget budget;
        budget.length = [&](const std::string& key) { return templateContextLength(msg, key); };
        budget.delay = safe_template::contextDelay;
        budget.read = [&](const std::string& key) -> std::optional<std::string> {
            if (key.find('.') != std::string::npos || key.rfind("list_", 0) == 0 || key == "uid" || key == "gid" || key == "selfId")
                if (auto value = templateContextValue(msg, key)) return value;
            return resolveReplyToken(msg, key, groups, deckReferences, false, legacyReferences);
        };
        const safe_template::Resolve reference = [&](const std::string& key, unsigned, safe_template::Budget& remaining) -> std::optional<std::string> {
            return safe_template::hold(resolveReplyToken(msg, "text:" + key, groups, deckReferences, false, legacyReferences), remaining);
        };
        const auto expanded = safe_template::expand(safe_template::compile(processed).nodes, {}, reference, 0, budget);
        return safe_template::materialize(expanded, {}, budget);
    }

private:
    std::optional<std::string> replyGlobalTextContent(const std::string& name) const {
        const auto legacyKey = "legacy." + name;
        if (i18n_.hasOverride(Locale::kZhHans, legacyKey)) return i18n_.tr(Locale::kZhHans, legacyKey);
        const auto mapped = legacyv2::msgKeyMap().find(name);
        if (mapped != legacyv2::msgKeyMap().end() && i18n_.hasOverride(Locale::kZhHans, mapped->second))
            return i18n_.tr(Locale::kZhHans, mapped->second);
        return std::nullopt;
    }

    std::optional<std::string> replyHelpEntryContent(const std::string& name, const Message* message = nullptr) const {
        if (message) {
            const auto loc = resolver_.resolve(*message);
            if (auto entry = selectHelpExact(toLower(trim(name)), *message, loc)) return renderSelectedHelp(*entry, *message, loc);
            return std::nullopt;
        }
        if (auto content = helpEntryContent(name)) return content;
        const auto key = "help.topic." + name;
        if (i18n_.hasOverride(Locale::kZhHans, key)) return i18n_.tr(Locale::kZhHans, key);
        if (const auto entry = findHelp(Locale::kZhHans, toLower(trim(name)))) {
            if (message && entry->legacyMod && legacyModHelpRenderer_) return legacyModHelpRenderer_(entry->key, *message);
            if (!entry->i18nKey.empty()) return i18n_.tr(Locale::kZhHans, entry->i18nKey);
            return entry->content;
        }
        return std::nullopt;
    }

    std::string resolveReplyToken(const Message& msg, const std::string& tok,
                                  const std::vector<std::string>& groups,
                                  CardDeck::ReferenceContext& deckReferences, bool escapedDeck, bool legacyReferences) {
        if (message_break::isFormFeed(tok) && !escapedDeck) return "\f";
        // Random choice: {a|b|c}
        // Unexpanded sample syntax is escaped or malformed, not shorthand.
        if (tok.rfind("sample:", 0) == 0) return "{" + tok + "}";
        if (tok.find('|') != std::string::npos) {
            std::vector<std::string> opts;
            std::string cur;
            for (char c : tok) { if (c == '|') { opts.push_back(cur); cur.clear(); } else cur += c; }
            opts.push_back(cur);
            return opts.empty() ? std::string() : pickFrom(opts);
        }
        if (tok == "nick") {
            std::string n = resolveNickDisplay(msg);
            std::string pre = cfg_.get<std::string>("dice/nick_prefix", std::string("<"));
            std::string suf = cfg_.get<std::string>("dice/nick_suffix", std::string(">"));
            return pre + n + suf;
        }
        if (tok == "name") return displayName(msg);    // 人物卡名 > .nn > {nick}
        if (tok == "user") return msg.senderId;
        // 变量三来源 × 乾净/带包裹（用户可按需选择是否显示包裹符号）。
        if (tok == "qqnick")  return qqNickOf(msg);               // QQ昵称（乾净）
        if (tok == "card")    return groupCardOf(msg);            // 群名片（乾净，无则空）
        if (tok == "pcname")  return pcNameOf(msg);               // 人物卡名（乾净，无则空）
        if (tok == "qqnickw") return nickWrap(qqNickOf(msg));     // QQ昵称（带包裹）
        if (tok == "cardw")   return nickWrap(groupCardOf(msg));  // 群名片（带包裹）
        if (tok == "pcnamew") return nickWrap(pcNameOf(msg));     // 人物卡名（带包裹）
        if (tok == "self") return resolveSelfCall(msg);          // 自称 (原版 {self})
        if (tok == "strSelfName") return resolveSelfName(msg);
        if (tok == "strSelfCall") return resolveSelfCall(msg);
        if (tok == "selfId") return msg.selfId;                  // 机器人 QQ 号 (原 {self} 含义)
        if (tok == "group") return msg.targetId;
        if (tok == "date") return utils::formatTimeInTimezone(std::time(nullptr), "%Y-%m-%d");
        if (tok == "time") return utils::formatTimeInTimezone(std::time(nullptr), "%H:%M:%S");
        if (tok.rfind("roll:", 0) == 0) {
            auto r = rollFor(msg, trim(tok.substr(5)));
            return r.ok() ? std::to_string(r.modifiedTotal) : std::string("?");
        }
        if (tok.rfind("draw:", 0) == 0) {
            std::string name = trim(tok.substr(5));
            // 与 .draw 指令一致：本群临时牌堆优先，其次文件牌堆。
            if (msg.type != MessageType::kPrivate) {
                json td = getTempDecks(msg);
                if (td.contains(name) && td[name].is_array() && !td[name].empty()) {
                    std::vector<std::string> items;
                    for (auto& e : td[name]) if (e.is_string()) items.push_back(e.get<std::string>());
                    return items.empty() ? std::string("?") : pickChoice(items);
                }
            }
            if (!deck_.has(name)) return std::string("?");
            return deck_.drawFromDeck(name).value_or("");
        }
        // Explicit migrated references preserve file-only and per-reply depletion semantics.
        if (tok.rfind("deck:", 0) == 0) {
            if (escapedDeck) return "{" + tok + "}";
            const auto token = tok.substr(5);
            const auto name = !token.empty() && token.front() == '%' ? token.substr(1) : token;
            return deck_.has(name) ? deck_.expandReference(token, deckReferences) : "{" + tok + "}";
        }
        if (tok.rfind("help:", 0) == 0) {
            if (escapedDeck) return "{" + tok + "}";
            if (auto help = replyHelpEntryContent(tok.substr(5), &msg)) return *help;
            return "{" + tok + "}";
        }
        if (tok.rfind("text:", 0) == 0) {
            if (escapedDeck) return "{" + tok + "}";
            if (auto content = replyGlobalTextContent(tok.substr(5))) return expandHelpRefs(*content, msg);
            return "{" + tok + "}";
        }
        if (tok.rfind("api:", 0) == 0) return fetchApi(trim(tok.substr(4)));   // {api:URL} 外部请求
        // {counter:name} — resolves to the current counter value (set by CausalRuleManager)
        if (tok.rfind("counter:", 0) == 0) {
            std::string cname = trim(tok.substr(8));
            auto it = counterContext_.find(cname);
            return it != counterContext_.end() ? it->second : std::string("0");
        }
        if (!tok.empty() && tok[0] == '$') {
            int n = parseIntOr(tok.substr(1), -1);
            if (n >= 0 && n < (int)groups.size()) return groups[n];
            return "";
        }
        // 通用引用（对齐旧版 Dice 语义）：上下文变量未命中后依次尝试
        // 全局文案（CustomMsg.json 导入的 legacy.* 覆盖）→ 牌堆 → 帮助词条 →
        // 内联骰子算式（{%_1D3} 这类）；都不命中才原样保留。
        {
            const std::string legacyKey = "legacy." + tok;
            if (i18n_.hasOverride(dice::Locale::kZhHans, legacyKey))
                return expandHelpRefs(i18n_.tr(dice::Locale::kZhHans, legacyKey), msg);
            if (legacyReferences) if (auto content = replyGlobalTextContent(tok)) return expandHelpRefs(*content, msg);
            const std::string deckName = !tok.empty() && tok.front() == '%' ? tok.substr(1) : tok;
            if (legacyReferences && !escapedDeck && deck_.has(deckName)) return deck_.expandReference(tok, deckReferences);
            if (auto h = helpEntryContent(tok)) return expandHelpRefs(*h, msg);
            if (legacyReferences) if (auto h = replyHelpEntryContent(tok, &msg)) return *h;
            std::string dx = tok;
            while (!dx.empty() && (dx.front() == '%' || dx.front() == '_')) dx.erase(dx.begin());
            if (looksDiceExpr(dx)) { auto r = rollFor(msg, dx); if (r.ok()) return std::to_string(r.modifiedTotal); }
        }
        return "{" + tok + "}";   // unknown → leave as-is
    }

    // ─── {api:URL} 外部 HTTP 请求 (#49) ──────────────────────
    // 默认关闭（config dice/api_enabled）。同步走 curl（与日志上传同路），带超时/
    // 体积上限；SSRF 防护：仅 http/https、拦截私网/环回/链路本地、可选白名单、拒绝
    // shell 不安全字符。结果裁剪后替换。失败/被拦截 → 空串。
    bool apiEnabled() const {
        try { json all = cfg_.getAll();
            if (all.contains("dice") && all["dice"].contains("api_enabled")) return all["dice"]["api_enabled"].get<bool>();
        } catch (...) {} return false;
    }
    // T8（兼容海豹及旧 Dice! Lua）：插件 fetch 严格模式开关。默认 false = 可访问
    // 公网 HTTP(S)，仍拦截私网/环回/危险 URL；true = 再要求 api_enabled + 白名单。
    bool jsFetchStrictEnabled() const {
        try { json all = cfg_.getAll();
            if (all.contains("dice") && all["dice"].contains("js_fetch_strict")) return all["dice"]["js_fetch_strict"].get<bool>();
        } catch (...) {} return false;
    }
    int apiTimeout() const {
        try { json all = cfg_.getAll();
            if (all.contains("dice") && all["dice"].contains("api_timeout")) { int t = all["dice"]["api_timeout"].get<int>(); if (t > 0 && t <= 30) return t; }
        } catch (...) {} return 5;
    }
    std::vector<std::string> apiWhitelist() const {
        std::vector<std::string> v;
        try { json all = cfg_.getAll();
            if (all.contains("dice") && all["dice"].contains("api_whitelist") && all["dice"]["api_whitelist"].is_array())
                for (auto& e : all["dice"]["api_whitelist"]) if (e.is_string()) v.push_back(e.get<std::string>());
        } catch (...) {} return v;
    }
    // Scheme + shell-safety + SSRF host blocklist (localhost / LAN). No whitelist.
    // @p allowLocal: installed plugins may talk to services on this machine or LAN.
    bool isHostSafe(const std::string& url, bool allowLocal = false) const {
        std::string lo = toLower(url);
        if (lo.rfind("http://", 0) != 0 && lo.rfind("https://", 0) != 0) return false;
        for (unsigned char c : url)
            if (c <= 0x20 || c == '"' || c == '`' || c == '$' || c == '\\') return false;

        size_t s = url.find("://");
        if (s == std::string::npos) return false;
        s += 3;
        const size_t e = url.find_first_of("/?#", s);
        std::string authority = toLower(url.substr(
            s, e == std::string::npos ? std::string::npos : e - s));
        // curl accepts userinfo and resolves the host after '@'. Rejecting it entirely
        // prevents strings such as public.example@127.0.0.1 from bypassing host checks.
        if (authority.empty() || authority.find('@') != std::string::npos) return false;

        auto validPort = [](const std::string& port) {
            if (port.empty()) return false;
            for (unsigned char c : port) if (!std::isdigit(c)) return false;
            try {
                const int value = std::stoi(port);
                return value > 0 && value <= 65535;
            } catch (...) { return false; }
        };

        std::string host;
        if (authority.front() == '[') {
            const size_t close = authority.find(']');
            if (close == std::string::npos) return false;
            host = authority.substr(1, close - 1);
            if (close + 1 < authority.size()) {
                if (authority[close + 1] != ':' ||
                    !validPort(authority.substr(close + 2))) return false;
            }
        } else {
            const size_t colon = authority.rfind(':');
            if (colon != std::string::npos) {
                // Unbracketed IPv6 is ambiguous in a URL authority and is rejected.
                if (authority.find(':') != colon || !validPort(authority.substr(colon + 1)))
                    return false;
                host = authority.substr(0, colon);
            } else {
                host = authority;
            }
        }
        while (!host.empty() && host.back() == '.') host.pop_back();
        if (host.empty()) return false;
        if (allowLocal) return true;

        if (host == "localhost" ||
            (host.size() > 10 && host.compare(host.size() - 10, 10, ".localhost") == 0) ||
            (host.size() > 6 && host.compare(host.size() - 6, 6, ".local") == 0))
            return false;

        // IPv6 loopback, unspecified, ULA, link-local and IPv4-mapped addresses.
        if (host.find(':') != std::string::npos) {
            if (host == "::" || host == "::1" || host.rfind("::ffff:", 0) == 0 ||
                host.rfind("fc", 0) == 0 || host.rfind("fd", 0) == 0 ||
                host.rfind("fe8", 0) == 0 || host.rfind("fe9", 0) == 0 ||
                host.rfind("fea", 0) == 0 || host.rfind("feb", 0) == 0)
                return false;
            return true;
        }

        // Reject non-canonical numeric IPv4 forms (integer/octal/short forms), then
        // block non-public ranges for ordinary dotted-decimal addresses.
        bool numeric = true;
        for (unsigned char c : host)
            if (!std::isdigit(c) && c != '.') { numeric = false; break; }
        if (numeric) {
            std::array<int, 4> octets{};
            size_t begin = 0;
            int count = 0;
            while (begin <= host.size() && count < 4) {
                const size_t dot = host.find('.', begin);
                const std::string part = host.substr(
                    begin, dot == std::string::npos ? std::string::npos : dot - begin);
                if (part.empty() || (part.size() > 1 && part.front() == '0')) return false;
                try {
                    const int value = std::stoi(part);
                    if (value < 0 || value > 255) return false;
                    octets[count++] = value;
                } catch (...) { return false; }
                if (dot == std::string::npos) { begin = host.size() + 1; break; }
                begin = dot + 1;
            }
            if (count != 4 || begin <= host.size()) return false;
            const int a = octets[0], b = octets[1];
            if (a == 0 || a == 10 || a == 127 || a >= 224 ||
                (a == 100 && b >= 64 && b <= 127) ||
                (a == 169 && b == 254) ||
                (a == 172 && b >= 16 && b <= 31) ||
                (a == 192 && b == 168) ||
                (a == 198 && (b == 18 || b == 19)))
                return false;
        }
        return true;
    }
    bool isApiUrlAllowed(const std::string& url) const {
        if (!isHostSafe(url)) return false;
        const size_t s = url.find("://") + 3;
        const size_t e = url.find_first_of("/?#", s);
        std::string authority = toLower(url.substr(
            s, e == std::string::npos ? std::string::npos : e - s));
        std::string host;
        if (!authority.empty() && authority.front() == '[') {
            const size_t close = authority.find(']');
            host = authority.substr(1, close - 1);
        } else {
            const size_t colon = authority.rfind(':');
            host = authority.substr(0, colon);
        }
        while (!host.empty() && host.back() == '.') host.pop_back();

        auto wl = apiWhitelist();
        if (!wl.empty()) {
            bool ok = false;
            for (auto w : wl) {
                w = toLower(w);
                if (const size_t scheme = w.find("://"); scheme != std::string::npos)
                    w.erase(0, scheme + 3);
                if (const size_t slash = w.find_first_of("/:?#"); slash != std::string::npos)
                    w.erase(slash);
                while (!w.empty() && (w.front() == '.' || w.front() == '*')) w.erase(w.begin());
                while (!w.empty() && w.back() == '.') w.pop_back();
                if (w.empty()) continue;
                if (host == w ||
                    (host.size() > w.size() &&
                     host.compare(host.size() - w.size(), w.size(), w) == 0 &&
                     host[host.size() - w.size() - 1] == '.')) {
                    ok = true;
                    break;
                }
            }
            if (!ok) return false;
        }
        return true;
    }
    std::string fetchApi(const std::string& url) {
        if (!apiEnabled() || !isApiUrlAllowed(url)) return "";
        dice::http::Fetch req;
        req.url = url;
        req.timeoutSec = apiTimeout();
        req.maxBytes = 65536;
        req.allowHttp = true;
        std::string out = trim(dice::http::fetch(req).body);
        // 裁剪：按码点近似截断到 ~600 字（避免刷屏）。
        if (out.size() > 600) { size_t cut = 600; while (cut < out.size() && (out[cut] & 0xC0) == 0x80) ++cut; out = out.substr(0, cut) + "\xe2\x80\xa6"; }
        return out;
    }

public:
    /// Return (and clear) any pending reply-quote override set during the last
    /// handleMessage(). Empty = quote the triggering message as usual. See #10.
    std::string takeQuoteOverride() { auto q = quoteOverride_; quoteOverride_.clear(); return q; }

    // Set/clear the counter context for {counter:name} resolution in renderReply.
    // CausalRuleManager calls setCounterContext() before rendering a causal reply,
    // then clearCounterContext() after.
    void setCounterContext(const std::map<std::string, std::string>& ctx) { counterContext_ = ctx; }
    void clearCounterContext() { counterContext_.clear(); }

private:
    /// Replace legacy original-Dice! variable placeholders with DiceNext
    /// equivalents so that flavor texts from GlobalVar.cpp render correctly.
    /// e.g. {pc}→{nick}, {char}→{nick}, {attr}→{$0}, {dice_exp}→{$0}
    static std::string applyLegacyVarAliases(const std::string& tmpl) {
        // Only process if the template contains a known legacy variable.
        // Simple string replacement (not regex) for performance and safety.
        if (tmpl.find('{') == std::string::npos) return tmpl;
        static const std::pair<std::string, std::string> aliases[] = {
            {"{pc}",       "{nick}"},
            {"{char}",     "{nick}"},
            {"{attr}",     "{$0}"},
            {"{dice_exp}", "{$0}"},
            {"{reason}",   "{$1}"},
            {"{turn}",     "{time}"},
        };
        std::string out = tmpl;
        for (auto& [from, to] : aliases) {
            size_t pos = 0;
            while ((pos = out.find(from, pos)) != std::string::npos) {
                out.replace(pos, from.size(), to);
                pos += to.size();
            }
        }
        return out;
    }

    std::map<std::string, std::string> counterContext_;  // {counter:name} → value

public:   // 以下方法供 main.cpp / api_service 调用（GLM 误插的 private: 把它们困住导致编译失败，恢复 public）
    /// Blacklist/trust ops for JS plugins' seal.ban.*  (op: ban/trust/remove).
    void jsBanOp(const std::string& op, const std::string& address, const std::string& reason) {
        const int type = address.starts_with("QQ-Group:") ? 1 : 0;
        const std::string id = type == 1 ? address.substr(9) : address;
        if (id.empty()) return;
        if (op == "ban" || op == "trust") {
            const int list = op == "ban" ? 0 : 1;
            const bool fresh = !banlistHas(type, list, id);
            banlistAdd(type, list, id, reason);
            if (fresh) notifyListChange(type, list, id, true, reason);
        } else if (op == "remove") {
            if (banlistRemove(type, 0, id)) notifyListChange(type, 0, id, false);
            if (banlistRemove(type, 1, id)) notifyListChange(type, 1, id, false);
        }
    }

    /// 主人主动拉黑（.blackqq/.blackgroup 新增）时的外部钩子——云黑上报挂在这里
    /// （main.cpp 接线到 cloudban_service）。参数：targetType("user"/"group")、id、reason。
    std::function<void(const std::string&, const std::string&, const std::string&)> onMasterBan;

    /// 骰主 .system update 用的更新服务入口（main.cpp 接到 UpdateService）。
    /// 未接线时该指令回报「不可用」。
    struct UpdateControl {
        std::function<nlohmann::json()> status;
        std::function<bool(std::string&)> check;     // 强制检查
        std::function<bool(std::string&)> download;
        std::function<bool(std::string&)> install;   // 安装并重启
        explicit operator bool() const { return status && check && download && install; }
    };
    UpdateControl updateControl;

    /// 云黑同步（cloudban_service）需要的本地黑名单操作转发（banlist* 本体在 private 区，
    /// 语义不变：自带去重/存在性判断）。
    bool cloudBanHas(int type, int list, const std::string& id) const { return banlistHas(type, list, id); }
    void cloudBanAdd(int type, int list, const std::string& id, const std::string& reason) { banlistAdd(type, list, id, reason); }
    bool cloudBanRemove(int type, int list, const std::string& id) { return banlistRemove(type, list, id); }

    /// Gated HTTP request for JS plugins' global fetch(). Reuses the external-API
    /// switch + SSRF/host blocklist + whitelist (#49). Method/headers/body are
    /// passed to curl via a config file (NOT the shell) so JSON bodies and header
    /// values can't inject. Returns the response body; @p status carries the HTTP
    /// code back (0 = blocked/failed). @p headerLines = "\n"-joined "K: V".
    std::string jsHttpFetch(const std::string& method, const std::string& url,
                            const std::string& headerLines, const std::string& body, int& status,
                            bool openMode = false) {
        status = 0;
        // openMode 对齐海豹 JS fetch 与旧 Dice! Lua http：插件可以访问公网与本机、内网服务，
        // 只检查协议与 shell 字符。strict 时改用总开关与白名单。
        if (openMode && !jsFetchStrictEnabled()) {
            if (!isHostSafe(url, true)) return "";
        } else {
            if (!apiEnabled() || !isApiUrlAllowed(url)) return "";
        }
        std::string m;
        for (char c : method) m += (char)std::toupper((unsigned char)c);
        if (m.empty()) m = "GET";

        dice::http::Fetch req;
        req.url = url;
        req.method = m;
        req.body = body;
        req.timeoutSec = apiTimeout();
        req.maxBytes = 2097152;
        req.allowHttp = true;
        req.cancelled = [] { return ScriptExecution::expired(); };
        std::istringstream hs(headerLines);
        std::string line;
        while (std::getline(hs, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            const auto colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string name = line.substr(0, colon);
            std::string value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.erase(value.begin());
            req.headers.emplace_back(std::move(name), std::move(value));
        }
        const auto fetched = dice::http::fetch(req);
        if (fetched.cancelled || !fetched.transportOk()) return "";
        status = fetched.http;
        return fetched.body;
    }

    /// Gate-free GET for plugin update checks/downloads (admin-initiated from the
    /// panel). Enforces the SSRF host blocklist but NOT the api-enabled switch or
    /// whitelist (update URLs are arbitrary plugin homepages). @p status = HTTP code.
    std::string fetchPluginUrl(const std::string& url, int& status) {
        status = 0;
        if (!isHostSafe(url)) return "";
        dice::http::Fetch req;
        req.url = url;
        req.timeoutSec = 15;
        req.maxBytes = 2097152;
        req.allowHttp = true;
        const auto fetched = dice::http::fetch(req);
        if (!fetched.transportOk()) return "";
        status = fetched.http;
        return fetched.body;
    }

    /// Append a transcript line for every message while a group log is recording.
    /// Called from the message loop (records the user line and, if any, the reply).
    // ── 日志内图片：提取 / 可选落地下载 ─────────────────────────
    bool saveLogImages(const Message& msg) const {
        return diceSettingsFor(msg).value("save_log_images", false);
    }
    // 从原始消息提取图片引用（[CQ:image,url=/file=..] 与 海豹 [图片:..]/[图:..]）→ JSON 数组串。
    std::string extractImageRefs(const std::string& raw) const { return logimages::refs(raw); }
    static std::string imageCodesToLabel(const std::string& text) { return logimages::labels(text); }
    static bool curlDownload(const std::string& url, const std::string& outPath) {
        dice::http::Fetch req;
        req.url = url;
        req.output = image_resources::fromUtf8(outPath);
        req.connectTimeoutSec = 4;
        req.timeoutSec = 8;
        req.allowHttp = true;
        const auto run = dice::http::fetch(req);
        std::error_code ec;
        if (!run.ok()) {
            std::filesystem::remove(image_resources::fromUtf8(outPath), ec);
            return false;
        }
        return std::filesystem::exists(image_resources::fromUtf8(outPath), ec);
    }
    // 把图片数组里的远端 url 落地到 data/logs/images/，成功的替换为本地文件名。
    std::string downloadLogImages(const std::string& jsonArr, int logId,
                                  const Message& msg, bool allowLocalAssets = false) const {
        nlohmann::json a;
        try { a = nlohmann::json::parse(jsonArr); } catch (...) { return jsonArr; }
        if (!a.is_array()) return jsonArr;
        const auto imageDirectory = image_resources::cacheDirectory("log");
        std::error_code ec; std::filesystem::create_directories(imageDirectory, ec);
        nlohmann::json out = nlohmann::json::array();
        int n = 0;
        for (auto& e : a) {
            std::string u = e.is_string() ? e.get<std::string>() : "";
            if (u.rfind("http", 0) != 0) {
                std::string selected;
                if (allowLocalAssets) if (auto resources = image_resources::current()) if (auto path = resources->resolve(u)) {
                    const auto relative = image_resources::utf8(path->lexically_relative(resources->root()));
                    // User-supplied local paths never enter this branch, and bot
                    // replies cannot publish private chat/log caches as assets.
                    if (!relative.starts_with("cache/")) {
                        if (imghost::mode(cfg_, msg.platform, msg.adapterId) == "generic")
                            selected = imghost::uploadGeneric(cfg_, image_resources::utf8(*path), msg.platform, msg.adapterId).value_or("");
                        else selected = u;
                    }
                }
                out.push_back(selected); continue;
            }
            std::string ext = "jpg";
            if (auto dot = u.find_last_of('.'); dot != std::string::npos && u.size() - dot <= 5) {
                ext = u.substr(dot + 1); if (auto qm = ext.find('?'); qm != std::string::npos) ext = ext.substr(0, qm);
            }
            std::string fname = "log" + std::to_string(logId) + "_" + std::to_string(nowEpoch()) + "_" + drogon::utils::getUuid() + "_" + std::to_string(n++) + "." + ext;
            std::string path = image_resources::utf8(imageDirectory / image_resources::fromUtf8(fname));
            if (!isHostSafe(u)) { out.push_back(imghost::mode(cfg_, msg.platform, msg.adapterId) == "qq" ? u : ""); continue; }   // SSRF 黑名单：内网/环回/控制字符一律不下载
            if (!curlDownload(u, path)) { out.push_back(imghost::mode(cfg_, msg.platform, msg.adapterId) == "qq" ? u : ""); continue; }   // 下载失败→保留临时 url
            // generic 图床：立即上传拿稳定 url（趁 QQ 链接还活着）；失败退回本地文件名。
            if (imghost::mode(cfg_, msg.platform, msg.adapterId) == "generic") {
                if (auto stable = imghost::uploadGeneric(cfg_, path, msg.platform, msg.adapterId)) { out.push_back(*stable); continue; }
            }
            out.push_back(imghost::mode(cfg_, msg.platform, msg.adapterId) == "generic" ? "" : fname);
        }
        return out.dump();
    }

    void prepareLogImages(GameLogMessageRow& row, const std::string& text,
                          const std::string& refs, const Message& msg, bool allowLocalAssets = false) {
        const auto mode = imghost::mode(cfg_, msg.platform, msg.adapterId);
        row.content = imageCodesToLabel(text);
        if (mode == "none") { row.images.clear(); return; }
        if (mode == "qq") {
            row.content = imghost::substituteImages(row.content, refs, nullptr);
            nlohmann::json originals = nlohmann::json::array();
            for (const auto& ref : nlohmann::json::parse(refs))
                originals.push_back(ref.is_string() ? qqmsg::imageUrl(ref.get<std::string>()) : std::string());
            row.images = saveLogImages(msg) ? downloadLogImages(originals.dump(), row.logId, msg) : originals.dump();
            return;
        }
        if (mode != "generic" && mode != "local") { row.images.clear(); return; }
        row.images = downloadLogImages(refs, row.logId, msg, allowLocalAssets);
        nlohmann::json urls = nlohmann::json::array();
        for (const auto& ref : nlohmann::json::parse(row.images)) {
            const auto value = ref.is_string() ? ref.get<std::string>() : std::string();
            std::string url;
            if (mode == "generic") url = qqmsg::imageUrl(value);
            else if (value.find("://") == std::string::npos && !value.empty()) {
                try { if (auto resources = image_resources::current()) {
                    auto path = resources->resolve(value);
                    if (!path) path = resources->resolve("/api/logs/images/" + value);
                    if (path) {
                        auto base = imghost::publicBase(cfg_, msg.platform, msg.adapterId);
                        if (!base.empty()) {
                            if (base.back() == '/') base.pop_back();
                            url = base + resources->share(image_resources::utf8(path->lexically_relative(resources->root())), true);
                        }
                    }
                } } catch (const std::exception& e) {
                    DICE_LOG_WARN_M("跑团日志", "日志图片公开失败：{}", e.what());
                }
            }
            urls.push_back(url);
        }
        // Do not fall back to the QQ URL when the selected host failed.
        row.content = imghost::substituteImages(row.content, urls.dump(), nullptr);
        // Only selected-source references may be backfilled by later exports.
        row.images = urls.dump();
    }

    void recordMessage(const Message& msg, const std::string& reply,
                       const nlohmann::json& commandInfo = nullptr) {
        recordIncoming(msg);
        if (!reply.empty()) recordBotReply(msg, reply, commandInfo);
    }

    /// 入站消息落游戏日志。与骰娘回复拆开——回复可能经 AI 后台线程润色/翻译
    /// 后才定稿，入站部分必须在消息线程即时记录且只记一次。
    /// 总开关、日志功能开关和会话状态共同决定是否写入，包括延迟生成的回复。
    bool isLiveLogLinkCommand(const Message& msg) const {
        auto body = commandBody(msg.content);
        if (!body) return false;
        std::istringstream input(*body);
        std::string cmd, sub;
        input >> cmd >> sub;
        sub = toLower(sub);
        return toLower(cmd) == "log" && (sub == "live" || sub == "fork");
    }
    void recordIncoming(const Message& msg) {
        if (isIdentityEmailCommand(msg) || isLiveLogLinkCommand(msg)) return;
        if (!isLogRecording(msg)) return;
        int logId = activeLogId(msg);
        if (logId <= 0) return;
        auto* st = db_.getLogStorage();   // transcripts live in logs.db
        if (!st) return;
        try {
            // Prefer the human-readable form (images→[图片], 表情→[表情], @ in原顺序)
            // so the transcript / 日志站 上传 are legible; fall back to raw/clean.
            std::string logContent = !msg.displayContent.empty() ? msg.displayContent
                                   : (!msg.rawContent.empty() ? msg.rawContent : msg.content);
            if (!logContent.empty()) {
                GameLogMessageRow m;
                // 存的是名字本身，不是回复里那个带包裹的显示形式。displayName 会套上
                // dice/nick_prefix|suffix（默认 <>），那是给「<希亚> 掷出了 27」这种
                // 文案用的；日志是存储，套进去之后上传到日志站，染色器按「名字不能以
                // < 开头」的规则解析，每一个玩家的行都会解析失败。
                m.logId = logId; m.messageId = msg.id; m.sender = displayNameRaw(msg); m.userId = msg.senderId;
                m.content = logContent; m.createdAt = nowIso();
                const auto raw = qqmsg::normalizeLogFaces(msg.rawContent.empty() ? msg.content : msg.rawContent);
                const auto imgs = extractImageRefs(raw);
                if (!imgs.empty()) {
                    // If an adapter omitted image placeholders from its display
                    // text, use the ordered raw transcript rather than lose URLs.
                    if (logimages::scan(logContent).size() != logimages::scan(raw).size()) logContent = raw;
                    prepareLogImages(m, logContent, imgs, msg);
                }
                st->insert(m);
            }
        } catch (...) {}
    }

    /// 骰娘回复落游戏日志（最终发送文本，含润色/翻译后的版本）。
    /// @p commandInfo 是这条回复对应指令的结构化结果（takeCommandInfo），没有就传 null。
    void recordBotReply(const Message& msg, const std::string& reply,
                        const nlohmann::json& commandInfo = nullptr) {
        if (isIdentityEmailCommand(msg) || isLiveLogLinkCommand(msg)) return;
        if (reply.empty() || !isLogRecording(msg)) return;
        int logId = activeLogId(msg);
        if (logId <= 0) return;
        auto* st = db_.getLogStorage();
        if (!st) return;
        try {
            GameLogMessageRow m;
            m.logId = logId; m.sender = i18n_.tr(localeForGroup(msg), "log.bot_name");
            m.userId = msg.selfId.empty() ? std::string("0") : msg.selfId;
            m.content = reply; m.createdAt = nowIso();
            if (commandInfo.is_object()) m.commandInfo = commandInfo.dump();
            // 骰娘回复也可能带图（[img,file=..]/自定义回复的图码），一并提取，
            // 供导出 HTML 内嵌 / 日志站替换稳定链接。本地资产引用无需下载。
            std::string rimgs = extractImageRefs(reply);
            if (!rimgs.empty()) prepareLogImages(m, reply, rimgs, msg, true);
            st->insert(m);
        } catch (...) {}
    }

    /// Auto-build / update a player's profile. Called for every processed
    /// message; @p didCommand bumps the command counter + last-command time.
    // total commands handled since this process started (non-empty reply = a command).
    static inline std::atomic<long> s_cmdCount{0};

    void recordPlayerActivity(const Message& msg, bool didCommand, bool countGroupHistory = true) {
        if (didCommand) s_cmdCount.fetch_add(1, std::memory_order_relaxed);
        if (msg.senderId.empty()) return;
        auto* st = db_.getStorage();
        if (!st) return;
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<PlayerProfileRow>(
                orm::where(orm::c(&PlayerProfileRow::platform) == msg.platform
                    and orm::c(&PlayerProfileRow::userId) == msg.senderId));
            if (rows.empty()) {
                PlayerProfileRow r;
                r.platform = msg.platform; r.userId = msg.senderId;
                const bool fallbackName = msg.extra.is_object()
                    && msg.extra.value("__sender_name_fallback", false);
                r.nickname = fallbackName ? std::string() : msg.senderName;
                r.trustLevel = 0;
                r.cmdCount = didCommand ? 1 : 0;
                r.groupCmdCount = didCommand && countGroupHistory && msg.type == MessageType::kGroup ? 1 : 0;
                r.lastCmdAt = didCommand ? nowIso() : "";
                r.createdAt = nowIso();
                r.lastSeenAt = r.createdAt;
                st->insert(r);
            } else {
                auto r = rows.front();
                const bool fallbackName = msg.extra.is_object()
                    && msg.extra.value("__sender_name_fallback", false);
                if (!fallbackName && !msg.senderName.empty()) r.nickname = msg.senderName;
                r.lastSeenAt = nowIso();
                if (didCommand) {
                    r.cmdCount += 1;
                    if (countGroupHistory && msg.type == MessageType::kGroup) r.groupCmdCount += 1;
                    r.lastCmdAt = nowIso();
                }
                st->update(r);
            }
            if (msg.type == MessageType::kGroup && !msg.targetId.empty()) {
                std::lock_guard lock(groupPresenceMutex());
                // Retention is measured in days; coalesce group writes within a minute.
                auto at = nowIso(); at.replace(17, at.size() - 17, "00.000Z");
                if (getGroupSettingFor(msg.platform, msg.targetId, "lastSeenAt", msg.adapterId) != at)
                    setGroupSettingFor(msg.platform, msg.targetId, "lastSeenAt", at, msg.adapterId,
                        msg.extra.is_object() ? msg.extra.value("__identity_native_target", msg.targetId) : msg.targetId);
                for (const auto& aid : {msg.adapterId, std::string()})
                    if (getGroupSettingFor(msg.platform, msg.targetId, "__recordExpired", aid) == "1")
                        setGroupSettingFor(msg.platform, msg.targetId, "__recordExpired", "0", aid);
            }
            if (didCommand) {
                recordUsageHour(1, 0);
                recordScopedUsage(msg, 1, 0, statisticsCommandKey(msg));
            }
        } catch (...) {}
    }

    /// Whether this platform user has successfully triggered at least one command
    /// in any group. Private commands and ordinary/custom-reply chat do not count.
    bool hasGroupCommandHistory(const std::string& platform, const std::string& userId) const {
        if (platform.empty() || userId.empty()) return false;
        auto* st = db_.getStorage();
        if (!st) return false;
        try {
            namespace orm = sqlite_orm;
            return st->count<PlayerProfileRow>(orm::where(
                orm::c(&PlayerProfileRow::platform) == platform
                and orm::c(&PlayerProfileRow::userId) == userId
                and orm::c(&PlayerProfileRow::groupCmdCount) > 0)) > 0;
        } catch (...) { return false; }
    }

    void recordUsageHour(long long commands, long long rolls) {
        auto* st = db_.getStorage();
        if (!st || (commands == 0 && rolls == 0)) return;
        const std::time_t t = std::time(nullptr);
        const std::string day = utils::formatTimeInTimezone(t, "%Y-%m-%d");
        const int hour = utils::timezoneTm(t).tm_hour;
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<UsageHourRow>(orm::where(
                orm::c(&UsageHourRow::day) == day
                and orm::c(&UsageHourRow::hour) == hour));
            if (rows.empty()) {
                UsageHourRow row;
                row.day = day;
                row.hour = hour;
                row.commandCount = commands;
                row.rollCount = rolls;
                st->insert(row);
            } else {
                auto row = rows.front();
                row.commandCount += commands;
                row.rollCount += rolls;
                st->update(row);
            }
        } catch (...) {}
    }

    std::string statisticsCommandKey(const Message& msg) const {
        auto body = commandBody(msg.content);
        if (!body) return "other";
        std::string head = toLower(trim(*body));
        const auto space = head.find_first_of(" \t\r\n");
        if (space != std::string::npos) head.resize(space);
        if (head.empty()) return "other";
        const auto starts = [&](const char* prefix) { return head.rfind(prefix, 0) == 0; };
        if (starts("rav") || starts("rcv") || starts("bav") || starts("ra")
            || starts("rc") || starts("rb") || starts("rp") || starts("rx")
            || starts("ba") || starts("sc")) return "check";
        if (starts("st") || starts("pc") || starts("coc") || starts("dnd")) return "card";
        if (starts("log")) return "log";
        if (starts("draw") || starts("deck")) return "deck";
        if (head[0] == 'r') return "roll";
        if (head.size() > 48) return "other";
        return head;
    }

    void recordScopedUsage(const Message& msg, long long commands, long long rolls,
                           const std::string& command, int checkBucket = -1) {
        if (commands == 0 && rolls == 0 && checkBucket < 0) return;
        auto* st = db_.getStorage();
        if (!st) return;
        const std::time_t now = std::time(nullptr);
        const std::string day = utils::formatTimeInTimezone(now, "%Y-%m-%d");
        const int hour = utils::timezoneTm(now).tm_hour;
        const std::string groupId = msg.type == MessageType::kPrivate ? std::string() : msg.targetId;
        const bool fallbackName = msg.extra.is_object()
            && msg.extra.value("__sender_name_fallback", false);
        const std::string userName = fallbackName ? std::string() : msg.senderName;
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<UsageScopeRow>(orm::where(
                orm::c(&UsageScopeRow::day) == day
                and orm::c(&UsageScopeRow::hour) == hour
                and orm::c(&UsageScopeRow::platform) == msg.platform
                and orm::c(&UsageScopeRow::adapterId) == msg.adapterId
                and orm::c(&UsageScopeRow::groupId) == groupId
                and orm::c(&UsageScopeRow::userId) == msg.senderId
                and orm::c(&UsageScopeRow::command) == command), orm::limit(1));
            UsageScopeRow row = rows.empty() ? UsageScopeRow{} : rows.front();
            if (rows.empty()) {
                row.day = day; row.hour = hour; row.platform = msg.platform;
                row.adapterId = msg.adapterId; row.groupId = groupId;
                row.userId = msg.senderId; row.userName = userName; row.command = command;
            } else if (!userName.empty()) {
                row.userName = userName;
            }
            row.commandCount += commands;
            row.rollCount += rolls;
            switch (checkBucket) {
                case static_cast<int>(SuccessLevel::kCritical): ++row.crit; break;
                case static_cast<int>(SuccessLevel::kExtreme):  ++row.extreme; break;
                case static_cast<int>(SuccessLevel::kHard):     ++row.hard; break;
                case static_cast<int>(SuccessLevel::kRegular):  ++row.regular; break;
                case static_cast<int>(SuccessLevel::kFailure):  ++row.fail; break;
                case static_cast<int>(SuccessLevel::kFumble):   ++row.fumble; break;
                default: break;
            }
            if (rows.empty()) st->insert(row); else st->update(row);
        } catch (...) {}
    }

    void recordDiceSamples(const Message& msg, int sides, const std::vector<int>& values) {
        if (sides < 2 || sides > 1000 || values.empty()) return;
        auto* st = db_.getStorage();
        if (!st) return;
        std::map<int, long long> deltas;
        for (int value : values)
            if (value >= 1 && value <= sides) ++deltas[value];
        if (deltas.empty()) return;
        const std::time_t now = std::time(nullptr);
        const std::string day = utils::formatTimeInTimezone(now, "%Y-%m-%d");
        const std::string groupId = msg.type == MessageType::kPrivate ? std::string() : msg.targetId;
        try {
            namespace orm = sqlite_orm;
            for (const auto& [value, delta] : deltas) {
                auto rows = st->get_all<DiceFaceStatRow>(orm::where(
                    orm::c(&DiceFaceStatRow::sides) == sides
                    and orm::c(&DiceFaceStatRow::face) == value), orm::limit(1));
                if (rows.empty()) {
                    DiceFaceStatRow row;
                    row.sides = sides; row.face = value; row.count = delta;
                    st->insert(row);
                } else {
                    auto row = rows.front();
                    row.count += delta;
                    st->update(row);
                }
                auto scoped = st->get_all<ScopedDiceFaceStatRow>(orm::where(
                    orm::c(&ScopedDiceFaceStatRow::day) == day
                    and orm::c(&ScopedDiceFaceStatRow::platform) == msg.platform
                    and orm::c(&ScopedDiceFaceStatRow::adapterId) == msg.adapterId
                    and orm::c(&ScopedDiceFaceStatRow::groupId) == groupId
                    and orm::c(&ScopedDiceFaceStatRow::sides) == sides
                    and orm::c(&ScopedDiceFaceStatRow::face) == value), orm::limit(1));
                if (scoped.empty()) {
                    ScopedDiceFaceStatRow row;
                    row.day = day; row.platform = msg.platform; row.adapterId = msg.adapterId;
                    row.groupId = groupId; row.sides = sides; row.face = value; row.count = delta;
                    st->insert(row);
                } else {
                    auto row = scoped.front();
                    row.count += delta;
                    st->update(row);
                }
            }
            recordUsageHour(0, static_cast<long long>(values.size()));
            recordScopedUsage(msg, 0, static_cast<long long>(values.size()), "");
        } catch (...) {}
    }

    void recordSimpleDiceResult(const Message& msg, const std::string& expression,
                                const std::vector<int>& values) {
        std::smatch match;
        static const std::regex simpleDice(R"(^\s*(\d*)[dD](\d+)\s*$)");
        if (!std::regex_match(expression, match, simpleDice)) return;
        int sides = parseIntOr(match[2].str(), 0);
        recordDiceSamples(msg, sides, values);
    }

    // ─── 调度 (#48 定时任务 / #47 不活跃自动退群) ─────────────
    static std::string todayYMD() {
        return utils::formatTimeInTimezone(std::time(nullptr), "%Y-%m-%d");
    }
    /// Called only for an actual command, not ordinary chat or custom replies.
    /// Keep the original inactivity day and a precise UTC time per bot account.
    void markGroupActive(const std::string& platform, const std::string& gid,
                         const std::string& adapterId = {}, const std::string& endpointId = {}) {
        if (gid.empty()) return;
        const auto day = todayYMD();
        const auto at = utils::nowIso8601();
        setGroupSettingFor(platform, gid, "lastActiveAt", day);
        setGroupSettingFor(platform, gid, "lastCommandAt", at);
        if (!adapterId.empty()) {
            setGroupSettingFor(platform, gid, "lastActiveAt", day, adapterId, endpointId);
            setGroupSettingFor(platform, gid, "lastCommandAt", at, adapterId, endpointId);
        }
    }
    /// "YYYY-MM-DD" → 距今整天数（正午锚点避开 DST 边界）；无法解析 → -1。
    static int daysSinceYmd(const std::string& ymd) {
        if (ymd.size() < 10) return -1;
        std::tm tm{};
        try { tm.tm_year = std::stoi(ymd.substr(0, 4)) - 1900;
              tm.tm_mon  = std::stoi(ymd.substr(5, 2)) - 1;
              tm.tm_mday = std::stoi(ymd.substr(8, 2)); } catch (...) { return -1; }
        tm.tm_hour = 12;
        std::time_t then = std::mktime(&tm);
        if (then <= 0) return -1;
        int d = static_cast<int>((std::time(nullptr) - then) / 86400.0);
        return d < 0 ? 0 : d;
    }
    /// 距某群上次活跃的天数（按 lastActiveAt）。无记录 → 一个很大的数（视为长期不活跃）。
    int groupInactiveDays(const std::string& platform, const std::string& gid) const {
        int d = daysSinceYmd(groupSettingValue(platform, gid, "lastActiveAt"));
        return d < 0 ? 100000 : d;
    }
    /// 校验定时任务条件串。合法：空（无条件）或 inactive<op>N（op ∈ >= > <= < == =）。
    /// 网页保存时先过这关，别让拼错的条件（如 inactve>=7）静默变成「无条件天天执行」。
    static bool isValidScheduledCondition(const std::string& cond) {
        std::string c = trim(cond);
        if (c.empty()) return true;
        std::string lc = toLower(c);
        if (lc.rfind("inactive", 0) != 0) return false;
        std::string rest = trim(lc.substr(8));
        std::string op; size_t i = 0;
        while (i < rest.size() && (rest[i] == '>' || rest[i] == '<' || rest[i] == '=')) op += rest[i++];
        if (op != ">=" && op != ">" && op != "<=" && op != "<" && op != "==" && op != "=") return false;
        std::string num = trim(rest.substr(i));
        if (num.empty()) return false;
        for (char ch : num) if (ch < '0' || ch > '9') return false;
        return true;
    }
    /// 因果条件求值（定时任务）。空 → 恒真。支持：
    ///   inactive>=N / inactive>N / inactive<N（本群 N 天无指令）。
    /// 无法识别的旧数据仍放行（新数据已被 isValidScheduledCondition 挡在保存时），但留日志。
    bool evalScheduledCondition(const std::string& cond, const std::string& platform,
                                const std::string& type, const std::string& targetId) const {
        std::string c = trim(cond);
        if (c.empty()) return true;
        if (type == "private") return true;   // 不活跃判定只对群有意义
        // 解析 inactive<op>N
        std::string lc = toLower(c);
        if (lc.rfind("inactive", 0) == 0) {
            std::string rest = trim(lc.substr(8));
            std::string op; size_t i = 0;
            while (i < rest.size() && (rest[i] == '>' || rest[i] == '<' || rest[i] == '=')) op += rest[i++];
            int n = parseIntOr(trim(rest.substr(i)), 0);
            int days = groupInactiveDays(platform, targetId);
            if (op == ">=") return days >= n;
            if (op == ">")  return days > n;
            if (op == "<=") return days <= n;
            if (op == "<")  return days < n;
            if (op == "==" || op == "=") return days == n;
            return days >= n;   // 默认 >=
        }
        DICE_LOG_INFO("scheduled condition '{}' 无法识别，按无条件放行（建议在网页重新保存该任务）", cond);
        return true;
    }

    /// 按平台挑已连接适配器。多平台在线时严禁「拿第一个适配器」发别的平台的目标
    /// （群号跨平台没有意义，会把消息发进错误平台的同号会话）。
    /// platform 为空（老数据）才退回任意已连接适配器。
    AdapterPtr adapterForPlatform(const std::string& platform) const {
        AdapterPtr any;
        for (auto& x : adapters_.allAdapters()) {
            if (!x->isConnected()) continue;
            if (!platform.empty() && x->platform() == platform) return x;
            if (!any) any = x;
        }
        return platform.empty() ? any : nullptr;
    }
    /// 定时任务选适配器：优先指定帐号（adapterId），否则退回平台任选。
    AdapterPtr adapterForTask(const std::string& adapterId, const std::string& platform) const {
        if (!adapterId.empty()) {
            auto a = adapters_.getAdapter(adapterId);
            return (a && a->isConnected()) ? a : nullptr;
        }
        return adapterForPlatform(platform);
    }
    /// Send one scheduled message to a target (定时任务). type: "group"|"private".
    /// 内容走 renderReply：支持 {self}{group}{date}{time}{roll:..}{draw:..}{a|b|c} 等变量/函数。
    /// 返回是否真的发出（false=目标平台无已连接适配器/目标为空）。
    bool sendScheduled(const std::string& adapterId, const std::string& platform, const std::string& type,
                       const std::string& targetId, const std::string& content) {
        auto a = adapterForTask(adapterId, platform);
        if (!a || targetId.empty()) {
            DICE_LOG_INFO("scheduled send skipped: adapter '{}' platform '{}' 无已连接适配器（target {}）",
                          adapterId, platform, targetId);
            return false;
        }
        Message lm; lm.platform = a->platform(); lm.targetId = targetId;
        lm.type = (type == "private") ? MessageType::kPrivate : MessageType::kGroup;
        auto context=activeProcessingContext;
        context.origin.platform=a->platform();context.origin.adapterId=a->id();
        context.origin.targetId=targetId;context.origin.targetType=type=="private"?"user":"group";
        context.origin.targetName.clear();
        if(type!="private"){context.origin.groupId=targetId;context.origin.groupName.clear();}
        ProcessingScope targetScope(std::move(context));
        std::string text = applySelf(lm, renderReply(lm, content, "", MatchType::kKeyword));
        if (type == "private") a->sendPrivateMessage(targetId, text);
        else a->sendGroupMessageCQ(targetId, text);
        return true;
    }
    bool runScheduledPluginCommand(const std::string& adapterId, const std::string& platform,
                                   const std::string& targetType, const std::string& targetId,
                                   const std::string& command) {
        if (!scheduledPluginCommand_) {
            DICE_LOG_ERROR("scheduled plugin command skipped: bridge unavailable");
            return false;
        }
        std::string error;
        const bool ok = scheduledPluginCommand_(
            adapterId, platform, targetType, targetId, command, &error);
        if (!ok) DICE_LOG_ERROR("scheduled plugin command '{}' failed: {}", command, error);
        return ok;
    }
    /// 所有已知群 [(platform, groupId)]（有 enabled 配置行、未退群、未删除记录）。
    /// 定时任务 targetId="*" 的展开来源。
    std::vector<std::pair<std::string, std::string>> allKnownGroups() const {
        std::vector<std::pair<std::string, std::string>> out;
        auto* st = db_.getStorage(); if (!st) return out;
        try {
            std::set<std::pair<std::string, std::string>> skip;
            std::vector<std::pair<std::string, std::string>> all;
            std::set<std::pair<std::string, std::string>> seen;
            for (auto& r : st->get_all<GroupSettingRow>()) {
                auto key = std::make_pair(r.platform, r.groupId);
                if (r.key == "enabled" && seen.insert(key).second) all.push_back(key);
                if ((r.key == "left" || r.key == "__removed") && r.value == "1") skip.insert(key);
            }
            for (auto& k : all) if (!skip.count(k)) out.push_back(k);
        } catch (...) {}
        return out;
    }
    /// 指定帐号（adapterId）在跑的群：[(公共群号, 原生端点)]，排除已退群/删除/退群中。
    /// targetId="*" 且任务指定了具体适配器时的展开来源。
    std::vector<std::pair<std::string, std::string>> allKnownAccountGroups(const std::string& adapterId) const {
        std::vector<std::pair<std::string, std::string>> out;
        auto* st = db_.getStorage(); if (!st || adapterId.empty()) return out;
        try {
            namespace orm = sqlite_orm;
            std::map<std::string, std::string> endpoint;   // 公共群号 → 原生端点
            for (auto& r : st->get_all<GroupAccountSettingRow>(
                     orm::where(orm::c(&GroupAccountSettingRow::adapterId) == adapterId))) {
                if (r.key == "enabled" && r.value == "1") endpoint[r.groupId] = r.endpointId;
            }
            auto flag = [&](const std::string& gid, const std::string& key) {
                auto rows = st->get_all<GroupAccountSettingRow>(orm::where(
                    orm::c(&GroupAccountSettingRow::adapterId) == adapterId and
                    orm::c(&GroupAccountSettingRow::groupId) == gid and
                    orm::c(&GroupAccountSettingRow::key) == key), orm::limit(1));
                return !rows.empty() && rows.front().value == "1";
            };
            for (auto& [gid, ep] : endpoint)
                if (!flag(gid, "left") && !flag(gid, "__removed") && !flag(gid, "leaving"))
                    out.emplace_back(gid, ep.empty() ? gid : ep);
        } catch (...) {}
        return out;
    }

    /// 执行一条定时任务的动作（含 targetId="*" 的全群展开）。返回实际执行的目标数。
    /// @p force 单目标任务无视因果条件直接执行（网页「立即执行」）；
    ///          "*" 任务任何时候都尊重条件——强制对所有群退群等于自毁，不提供。
    int execScheduledAction(const ScheduledTaskRow& tk, bool force) {
        ProcessingOrigin origin;
        origin.platform=tk.platform;origin.adapterId=tk.adapterId;origin.entry=force?"网页后台立即执行定时任务":"自动定时任务";
        origin.targetId=tk.targetId;origin.targetType=tk.targetType=="private"?"user":"group";
        if(tk.targetId!="*" && tk.targetType!="private")origin.groupId=tk.targetId;
        adapters_.enrichLogOrigin(origin);
        ProcessingScope taskOrigin(ProcessingContext{{},"定时任务「"+tk.name+"」", "正在执行",origin});
        ProcessingScope logScope(ProcessingSource{"定时任务", tk.name, "", tk.action},
            force ? "面板立即执行" : "达到计划时间或条件");
        const std::string action = tk.action.empty() ? "send" : tk.action;
        if (action == "lua") {
            if (!luaTaskRun_) return 0;
            std::string error;
            const bool ok = luaTaskRun_(tk.content, &error);
            if (!ok) DICE_LOG_ERROR("scheduled Lua task '{}' failed: {}", tk.content, error);
            return ok ? 1 : 0;
        }
        if (action == "silence" || action == "unsilence")
            return setGlobalSilence(tk.adapterId, action == "silence") ? 1 : 0;
        if (tk.targetId == "*" && tk.targetType != "private") {
            int done = 0;
            if (!tk.adapterId.empty()) {
                for (auto& [gid, endpoint] : allKnownAccountGroups(tk.adapterId)) {
                    if (!evalScheduledCondition(tk.condition, tk.platform, "group", gid)) continue;
                    if (action == "leave") {
                        if (leaveGroupWith(tk.adapterId, tk.platform, endpoint, tk.content)) ++done;
                    } else if (action == "command") {
                        if (runScheduledPluginCommand(tk.adapterId, tk.platform, "group", endpoint, tk.content)) ++done;
                    } else if (sendScheduled(tk.adapterId, tk.platform, "group", endpoint, tk.content)) ++done;
                }
                return done;
            }
            for (auto& [plat, gid] : allKnownGroups()) {
                if (!tk.platform.empty() && plat != tk.platform) continue;
                if (!evalScheduledCondition(tk.condition, plat, "group", gid)) continue;
                if (action == "leave") { if (leaveGroupWith("", plat, gid, tk.content)) ++done; }
                else if (action == "command") {
                    if (groupSettingValue(plat, gid, "enabled") != "0"
                        && runScheduledPluginCommand("", plat, "group", gid, tk.content)) ++done;
                } else if (groupSettingValue(plat, gid, "enabled") != "0"
                         && sendScheduled("", plat, "group", gid, tk.content)) ++done;
            }
            return done;
        }
        if (!force && !evalScheduledCondition(tk.condition, tk.platform, tk.targetType, tk.targetId)) return 0;
        if (action == "leave") return leaveGroupWith(tk.adapterId, tk.platform, tk.targetId, tk.content) ? 1 : 0;
        if (action == "command")
            return runScheduledPluginCommand(tk.adapterId, tk.platform, tk.targetType, tk.targetId, tk.content) ? 1 : 0;
        return sendScheduled(tk.adapterId, tk.platform, tk.targetType, tk.targetId, tk.content) ? 1 : 0;
    }

    /// 开关全局静默。指定账号时只改这个账号；与全局值相同就去掉账号自己的设置。
    bool setGlobalSilence(const std::string& adapterId, bool silent) {
        if (adapterId.empty()) cfg_.set<bool>("dice/silent_global", silent);
        else if (cfg_.get<bool>("dice/silent_global", false) == silent)
            scoped_settings::setSection(cfg_, "account", adapterId, "dice", json::object(), json::array({"silent_global"}));
        else scoped_settings::setSection(cfg_, "account", adapterId, "dice", json{{"silent_global", silent}});
        return cfg_.save();
    }

    /// Leave a group with the given (already-rendered) reason. For #47.
    /// 返回是否执行（false=目标平台无已连接适配器/群号为空）。
    bool leaveGroupWith(const std::string& adapterId, const std::string& platform,
                        const std::string& gid, const std::string& reason) {
        auto a = adapterForTask(adapterId, platform);
        if (!a || gid.empty()) {
            DICE_LOG_INFO("scheduled leave skipped: adapter '{}' platform '{}' 无已连接适配器（group {}）",
                          adapterId, platform, gid);
            return false;
        }
        Message lm; lm.platform = a->platform(); lm.targetId = gid; lm.type = MessageType::kGroup;
        auto context=activeProcessingContext;
        context.origin.adapterId=a->id();context.origin.platform=a->platform();context.origin.groupId=gid;
        context.origin.groupName.clear();
        ProcessingScope leaveScope(std::move(context));
        if (!reason.empty()) a->sendGroupMessage(gid, applySelf(lm, reason));
        std::string cause = "主动退群";
        for (const auto& source : activeProcessingContext.sources)
            if (source.kind == "定时任务") cause = "定时任务「" + source.name + "」";
        const bool submitted = requestGroupLeave(a, gid, cause, "leave", reason);
        if (submitted) setGroupSettingFor(a->platform(), gid, kLeaveRequestedAt, leaveRequestStamp(), a->id());
        return submitted;
    }

private:
    Locale localeForGroup(const Message& msg) const { return resolver_.resolve(msg); }

    static std::string nowIso() {
        std::time_t t = std::time(nullptr);
        char buf[32];
#if defined(_WIN32)
        std::tm tmv{}; gmtime_s(&tmv, &t);
        std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", &tmv);
#else
        std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%S", std::gmtime(&t));
#endif
        return buf;
    }

    // ─── .text — template/expression test (SealDice 文本模板测试) ──
    /// Renders a template, evaluating every {token}: known variables (nick/user/
    /// group), {属性} → card value, otherwise {expr} → dice/arithmetic result.
    std::string handleText(Locale loc, const std::string& args, const Message& msg) {
        std::string tmpl = trim(args);
        if (tmpl.empty()) return i18n_.tr(loc, "fun.text.usage");
        tmpl = sample_template::expand(tmpl);
        std::string out; out.reserve(tmpl.size() + 16);
        for (size_t i = 0; i < tmpl.size();) {
            if (tmpl[i] == '{') {
                size_t end = tmpl.find('}', i + 1);
                if (end == std::string::npos) { out += tmpl[i++]; continue; }
                out += evalTextToken(msg, tmpl.substr(i + 1, end - i - 1));
                i = end + 1;
            } else out += tmpl[i++];
        }
        return out;
    }

    std::string evalTextToken(const Message& msg, const std::string& tok) {
        std::string t = trim(tok);
        if (t.empty()) return "";
        if (t == "nick" || t == "pc") return displayName(msg);
        if (t == "user") return msg.senderId;
        if (t == "group") return msg.targetId;
        // {属性} → character-card value, if it resolves.
        if (auto v = cards_.getAttr(msg.senderId, cardScope(msg), t)) return std::to_string(*v);
        // DiceScript 排在最前时 {…} 就是它的模板语法：文字、赋值、多条语句都可以。
        if (expressionOrder(msg).front() == "dicescript")
            if (auto run = runDiceScript(msg, t, rollOptions(msg).defaultFaces, ScriptRun::kText); run.ok) return run.detail;
        // Otherwise treat as a dice/arithmetic expression ({1d16}, {2+3}…).
        // A lone letter ({b}, {d}) is a placeholder, not a die.
        if (t.find_first_of("0123456789") == std::string::npos && !(containsText(t) && arith::hasArithmetic(t))) return "{" + tok + "}";
        auto r = rollFor(msg, t);
        if (r.ok()) return std::to_string(r.modifiedTotal);
        return "{" + tok + "}";   // leave unrecognized tokens untouched
    }

    std::string handleReply(Locale loc, const std::string& args, const Message& msg) {
        const std::string lower = toLower(trim(args));
        if (lower.empty()) return i18n_.tr(loc, "reply.usage");
        if (lower != "on" && lower != "off") return handleReplyEdit(loc, msg, trim(args), false);
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "group.private");
        // Dice! allowed any trusted user or a room host to toggle custom replies.
        if (senderTrust(msg) <= 0 && !senderIsGroupAdmin(msg))
            return i18n_.tr(loc, "gate.no_perm");
        setGroupSetting(msg, "replyDisabled", lower == "off" ? "1" : "0");
        return i18n_.tr(loc, lower == "on" ? "reply.on" : "reply.off");
    }

    // ─── .pc — multi-card management (new/tag/list/del/show) ─────

    /// Pick an @ target for proxy/card commands. When this bot is explicitly @'d,
    /// the other mentions are fellow bots rather than a proxy target: handle the
    /// command ourselves, even if QQ ordered the other bot before us in atList.
    std::string atTarget(const Message& msg) const {
        if (isAtSelf(msg)) return "";
        for (const auto& id : msg.atList) {
            if (id == "all") continue;
            if (!msg.selfId.empty() && id == msg.selfId) continue;
            if (isDiceBot(id)) continue;
            return id;
        }
        return "";
    }

    std::string cardLabel(Locale loc, const std::string& name) const {
        return name.empty() ? i18n_.tr(loc, "pc.default_name") : name;
    }

    /// Render one user's bound card in @p scope as "owner【name】: attrs".
    std::string renderCard(Locale loc, const std::string& user, const std::string& scope,
                           const std::string& owner, const Message* viewer = nullptr) {
        const auto name = rollCardName(user, cards_.boundCard(user, scope));
        auto attrs = cards_.getAttrs(user, scope);
        if (attrs.empty())
            return i18n_.tr(loc, "pc.show_empty",
                {{"owner", owner}, {"name", cardLabel(loc, name)}});
        std::vector<card_sheet::Item> items;
        appendNumericSheet(items, attrs, sheetMaxima(attrs, viewer, user, scope));
        const auto detail = renderSheet(loc, std::move(items), card_sheet::Mode::kFull);
        if (detail.empty())
            return i18n_.tr(loc, "pc.show_empty",
                {{"owner", owner}, {"name", cardLabel(loc, name)}});
        return i18n_.tr(loc, "pc.show",
            {{"owner", owner}, {"name", cardLabel(loc, name)}, {"detail", detail}});
    }

    // 「人」的称呼，区别于人物卡名：nn 优先，否则真实昵称，否则 userId。
    // 用于「谁的卡 / 谁在说话」这类上下文；人物卡名只用于跑团出目（displayName）。
    std::string personName(const Message& msg) const {
        std::string nn = getUserSetting(msg, "nick");
        if (!nn.empty()) return nn;
        return msg.senderName.empty() ? msg.senderId : msg.senderName;
    }
    // 读任意用户在某群的设置（查看他人时取对方 nn）。
    std::string getUserSettingOf(const std::string& userId, const std::string& group,
                                 const std::string& key) const {
        auto* st = db_.getStorage();
        if (!st) return "";
        try { namespace orm = sqlite_orm;
            auto rows = st->get_all<UserSettingRow>(
                orm::where(orm::c(&UserSettingRow::userId) == userId
                    and orm::c(&UserSettingRow::groupId) == group
                    and orm::c(&UserSettingRow::key) == key));
            if (!rows.empty()) return rows.front().value;
        } catch (...) {}
        return "";
    }
    // 只看目标本人的昵称和当前群的成员信息。
    std::string knownMemberName(const Message& msg, const std::string& uid) const {
        Message player;
        player.type = msg.type;
        player.targetId = msg.targetId;
        player.senderId = uid;
        if (auto nick = getUserSetting(player, "nick"); !nick.empty()) return nick;
        if (uid == msg.senderId) return resolveNickDisplay(msg);

        // 一些协议端直接在 @ 段带上当前群的显示名，另一些只给账号。
        if (auto names = msg.extra.find("atNames"); names != msg.extra.end() && names->is_object()) {
            if (auto it = names->find(uid); it != names->end() && it->is_string()) {
                auto name = trim(it->get<std::string>());
                if (name.starts_with('@')) name = trim(name.substr(1));
                if (!name.empty() && name != uid) return name;
            }
        }
        if (auto adapter = adapters_.getAdapter(msg.adapterId)) {
            auto name = adapter->cachedUserName(uid, cardScope(msg));
            if (!name.empty() && name != uid) return name;
        }
        return {};
    }

    std::string personNameOf(const Message& msg, const std::string& uid) const {
        if (uid.empty()) return personName(msg);
        auto name = knownMemberName(msg, uid);
        if (name.empty()) name = lookupNick(msg.platform, uid);
        return session_deck::memberLabel(name);
    }

    // 保留群和适配器，去掉操作者的名片及身份。人物卡由 displayName 按目标账号读取。
    Message playerView(const Message& msg, const std::string& uid) const {
        Message player = msg;
        player.senderId = uid;
        player.senderName = personNameOf(msg, uid);
        player.atList.clear();
        if (player.extra.is_object()) {
            for (const char* key : {"card", "role", "__identity_native_sender", "__identity_local_sender",
                                    "__identity_qualified_sender", "__identity_native_mentions", "atNames"})
                player.extra.erase(key);
        }
        return player;
    }

    std::string listMyCards(Locale loc, const Message& msg) {
        const std::string user = msg.senderId;
        const std::string scope = cardScope(msg);
        const std::string nick = personName(msg);   // 列表标题用「人」的称呼，非人物卡名
        auto names = cards_.listCards(user);
        if (names.empty()) return i18n_.tr(loc, "pc.list_empty", {{"nick", nick}});
        std::string bound = cards_.boundCard(user, scope);
        std::ostringstream list;
        bool first = true;
        int number = 0;
        for (const auto& n : names) {
            if (!first) list << "\n";          // 一行一条
            first = false;
            list << (n == bound ? "\xe2\x98\x85" : "\xe3\x80\x80") << ++number << ". ";  // ★当前绑定 / 全角空格占位
            list << cardLabel(loc, n) << "(" << cards_.attrCount(user, n) << ")";
        }
        return i18n_.tr(loc, "pc.list",
            {{"nick", nick}, {"count", std::to_string(names.size())}, {"list", list.str()}});
    }

    /// `.pc list` 里的序号换成卡名；已有同名的卡时以名字为准。
    std::string numberedCard(const std::string& user, const std::string& text) const {
        if (!isAllDigits(text) || cards_.cardExists(user, text)) return text;
        const auto names = cards_.listCards(user);
        const int number = parseIntOr(text, 0);
        return number >= 1 && number <= static_cast<int>(names.size()) ? names[number - 1] : text;
    }

    std::string handlePC(Locale loc, const std::string& input, const Message& msg, ReplyContext& context) {
        const std::string user = msg.senderId;
        const std::string args = cards_.cardExists(user, trim(input)) ? input : command_spacing::subcommand(input,
            {"new", "tag", "rename", "rn", "nn", "del", "rm", "show", "stat", "cpy", "copy", "type", "temp", "build", "redo"});
        const std::string scope = cardScope(msg);
        const std::string nick = personName(msg);   // 「人」的称呼，非人物卡名

        // ".pc @某人" / ".pc"+@ → view that user's bound card in this group.
        std::string target = atTarget(msg);

        auto [subRaw, rest] = splitCommand(args);
        std::string sub = toLower(trim(subRaw));
        std::string name = trim(rest);

        // `.cloud` 是主拼法。这一支静默转发过去：少了它，`.pc cloud` 会落到末尾
        // 「按名字绑定卡片」那条路——谁有一张叫 cloud 的卡就会被无声绑上。
        if (sub == "cloud") {
            if (!target.empty()) return i18n_.tr(loc, "cloud_card.private_only");
            return cloudAccountCommand(loc, name, msg);
        }

        auto showTarget = [&] {
            if (cards_.cardLocked(target, scope, "r")) return i18n_.tr(loc, "card.locked_r");
            context.select(playerView(msg, target));
            return renderCard(loc, target, scope, session_deck::memberLabel(personName(context.subject())));
        };
        // Bare ".pc": view the @'d user's card; otherwise show usage (use .pc list
        // to list your cards) — per user feedback, bare .pc returning help is clearer.
        if (sub.empty()) {
            if (!target.empty()) return showTarget();
            return i18n_.tr(loc, "pc.usage");
        }

        if (sub == "list") return listMyCards(loc, msg);

        if (sub == "status") {
            // Self-only entry point: never expose someone else's card through a shortcut.
            if (!target.empty() || !name.empty()) return i18n_.tr(loc, "qq_rich.status_usage");
            if (cards_.cardLocked(user, scope, "r")) return i18n_.tr(loc, "card.locked_r");
            auto card = characterStatus(loc, msg);
            if (card.vitals.empty()) return i18n_.tr(loc, "qq_rich.empty");
            card.statusOnly = true;
            card.original = qq_rich::statusText(card, I18n::outboundPresentationStyle());
            const auto reply = card.original;
            if (msg.platform == "qq_official" && msg.type != MessageType::kChannel)
                officialCard_ = std::make_shared<const qq_rich::Card>(std::move(card));
            return reply;
        }

        // ".pc rename <新名>"（重命名当前卡）或 ".pc rename <旧名> <新名>"。
        if (sub == "rename" || sub == "rn" || sub == "nn") {
            auto [a1, a2] = splitCommand(name);
            std::string oldName, newName;
            if (trim(a2).empty()) { oldName = cards_.boundCard(user, scope); newName = trim(a1); }
            else { oldName = numberedCard(user, trim(a1)); newName = trim(a2); }
            if (newName.empty()) return i18n_.tr(loc, "pc.rename_usage");
            if (oldName.empty()) return i18n_.tr(loc, "pc.no_bound");
            if (!cards_.cardExists(user, oldName)) return i18n_.tr(loc, "pc.not_found", {{"name", oldName}});
            if (cards_.cardExists(user, newName)) return i18n_.tr(loc, "pc.new_exists", {{"name", newName}});
            cards_.renameCard(user, oldName, newName);
            if (cards_.boundCard(user, scope) == oldName) cards_.bindCard(user, scope, newName);
            return i18n_.tr(loc, "pc.renamed", {{"nick", nick}, {"old", oldName}, {"new", newName}});
        }

        // ".pc untag all"：解除全部群与私聊的绑定。
        if (sub == "untagall" || (sub == "untag" && toLower(name) == "all")) {
            size_t count = 0;
            for (const auto& [group, card] : cards_.listBindings(user)) if (!card.empty()) { cards_.bindCard(user, group, ""); ++count; }
            return i18n_.tr(loc, "pc.unbound_all", {{"nick", nick}, {"count", std::to_string(count)}});
        }

        // ".pc untag" / ".pc off"：解除本群当前绑定（不删卡）。
        // 原版 ".pc tag" 不带卡名时同样是解除绑定。
        if (sub == "untag" || sub == "off" || sub == "unbind" || (sub == "tag" && name.empty())) {
            std::string b = cards_.boundCard(user, scope);
            if (b.empty()) return i18n_.tr(loc, "pc.no_bound");
            cards_.bindCard(user, scope, "");
            return i18n_.tr(loc, "pc.unbound", {{"nick", nick}, {"name", b}});
        }

        if (sub == "new") {
            if (name.empty()) return i18n_.tr(loc, "pc.new_usage");
            // 原版写法 `.pc new COC7:bg:希亚`：最后一段是卡名，前面的模板名逐个生成。
            if (const size_t colon = name.rfind(':'); colon != std::string::npos) {
                std::string presets;
                std::istringstream parts(name.substr(0, colon));
                bool known = true;
                for (std::string part; std::getline(parts, part, ':');) {
                    part = toLower(trim(part));
                    if (part.empty() || part == "coc" || part == "coc7") continue;
                    if (!cardPresets().count(part)) { known = false; break; }
                    presets += (presets.empty() ? "" : ":") + part;
                }
                const std::string card = trim(name.substr(colon + 1));
                if (known && !card.empty()) {
                    if (!cards_.createCard(user, card)) return i18n_.tr(loc, "pc.new_exists", {{"name", card}});
                    cards_.bindCard(user, scope, card);
                    const std::string created = i18n_.tr(loc, "pc.new", {{"nick", nick}, {"name", card}});
                    return presets.empty() ? created : created + "\n" + pcBuild(loc, msg, presets, false);
                }
            }
            if (!cards_.createCard(user, name))
                return i18n_.tr(loc, "pc.new_exists", {{"name", name}});
            cards_.bindCard(user, scope, name);
            return i18n_.tr(loc, "pc.new", {{"nick", nick}, {"name", name}});
        }

        if (sub == "tag") {
            name = numberedCard(user, name);
            if (!name.empty() && !cards_.cardExists(user, name))
                return i18n_.tr(loc, "pc.not_found", {{"name", name}});
            cards_.bindCard(user, scope, name);
            return i18n_.tr(loc, "pc.bound", {{"nick", nick}, {"name", cardLabel(loc, name)}});
        }

        if (sub == "del" || sub == "rm") {
            if (name.empty()) return i18n_.tr(loc, "pc.del_usage");
            name = numberedCard(user, name);
            if (name.empty()) return i18n_.tr(loc, "pc.del_usage");
            if (!cards_.deleteCard(user, name))
                return i18n_.tr(loc, "pc.not_found", {{"name", name}});
            if (cards_.boundCard(user, scope) == name) cards_.bindCard(user, scope, "");
            return i18n_.tr(loc, "pc.deleted", {{"nick", nick}, {"name", name}});
        }

        if (sub == "show") {
            // ".pc show" / ".pc show @某人" → view current (or target) card.
            if (!target.empty()) return showTarget();
            if (cards_.cardLocked(user, scope, "r")) return i18n_.tr(loc, "card.locked_r");
            return withOfficialCard(loc, msg, renderCard(loc, user, scope, nick, &msg));
        }
        if (sub == "stat") return handleHiy(loc, name, msg);
        if (sub == "clr") {
            const auto owned = cards_.listCards(user);
            if (toLower(name) != "all") return i18n_.tr(loc, "pc.clear_confirm", {{"count", std::to_string(owned.size())}});
            size_t removed = 0;
            for (const auto& card : owned)
                if (!cards_.cardLockedByName(user, card, "w") && cards_.deleteCard(user, card)) ++removed;
            for (const auto& [group, card] : cards_.listBindings(user))
                if (!cards_.cardExists(user, card)) cards_.bindCard(user, group, "");
            return i18n_.tr(loc, "pc.cards_cleared", {{"nick", nick}, {"count", std::to_string(removed)}});
        }

        if (sub == "cpy" || sub == "copy") {
            std::string destinationRaw, sourceRaw;
            size_t separator = name.find('=');
            size_t separatorLength = 1;
            if (separator == std::string::npos) {
                separator = name.find("\xef\xbc\x9d");  // full-width equals
                separatorLength = 3;
            }
            if (separator != std::string::npos) {
                destinationRaw = name.substr(0, separator);
                sourceRaw = name.substr(separator + separatorLength);
            } else {
                auto parsed = splitCommand(name);
                destinationRaw = std::move(parsed.first);
                sourceRaw = std::move(parsed.second);
            }
            const std::string destination = trim(destinationRaw);
            std::string source = trim(sourceRaw);
            if (source.empty()) source = cards_.boundCard(user, scope);
            if (destination.empty() || source.empty()) return i18n_.tr(loc, "pc.copy_usage");
            if (!cards_.cardExists(user, source))
                return i18n_.tr(loc, "pc.not_found", {{"name", source}});
            if (cards_.cardExists(user, destination)
                && cards_.cardLockedByName(user, destination, "w"))
                return i18n_.tr(loc, "card.locked_w");
            if (!cards_.copyCard(user, source, destination))
                return i18n_.tr(loc, "pc.copy_usage");
            return i18n_.tr(loc, "pc.copied", {{"source", source}, {"destination", destination}});
        }
        if (sub == "grp") {
            auto bindings = cards_.listBindings(user);
            if (bindings.empty()) return i18n_.tr(loc, "pc.groups_empty");
            std::string list;
            for (const auto& [group, card] : bindings) {
                if (!list.empty()) list += "\n";
                list += (group.empty() ? i18n_.tr(loc, "pc.private_scope") : group) + " -> " + card;
            }
            return i18n_.tr(loc, "pc.groups", {{"list", list}});
        }
        if (sub == "tojson") {
            std::string card = name.empty() ? cards_.boundCard(user, scope) : name;
            if (!cards_.cardExists(user, card))
                return i18n_.tr(loc, "pc.not_found", {{"name", cardLabel(loc, card)}});
            return cards_.exportCard(user, card).dump();
        }
        // DiceNext uses group rule systems instead of a second per-card template
        // switch.  Route the legacy spelling into that single source of truth.
        if (sub == "type") {
            const std::string setCmd = name.empty() ? "set show" : ("set " + name);
            return tryHandleSet(loc, msg, setCmd).value_or(i18n_.tr(loc, "fun.set.usage"));
        }
        if (sub == "temp") {
            if (const auto preset = cardPresets().find(toLower(name) == "coc7" || toLower(name) == "coc" ? "pc" : toLower(name));
                !name.empty() && preset != cardPresets().end()) {
                std::string items;
                for (const auto& item : preset->second) items += (items.empty() ? "" : "\n") + item.attr + "=" + item.src;
                return i18n_.tr(loc, "pc.template_items", {{"name", preset->first}, {"list", items}});
            }
            std::string list;
            for (const auto& [preset, items] : cardPresets()) {
                if (!list.empty()) list += "\n";
                list += preset + " (" + std::to_string(items.size()) + ")";
            }
            return i18n_.tr(loc, "pc.templates", {{"list", list}});
        }
        // ── 原版 CardTemp 移植：.pc build / redo（build/buildv）+ lock / unlock ──
        if (sub == "build") return pcBuild(loc, msg, name, false);
        if (sub == "redo")  return pcBuild(loc, msg, name, true);
        if (sub == "lock" || sub == "unlock") {
            std::string key = toLower(name); if (key.empty()) key = "w";
            if (key != "w" && key != "r") return i18n_.tr(loc, "pc.lock_usage");
            bool on = (sub == "lock");
            bool ok = on ? cards_.lockCard(user, scope, key) : cards_.unlockCard(user, scope, key);
            if (!ok) return i18n_.tr(loc, on ? "pc.lock_already" : "pc.unlock_missing", {{"key", key}});
            return i18n_.tr(loc, on ? "pc.locked" : "pc.unlocked", {{"key", key}});
        }

        // ".pc <名字>" shorthand: bind an existing card by name.
        const std::string bare = numberedCard(user, trim(args));
        if (cards_.cardExists(user, bare)) {
            cards_.bindCard(user, scope, bare);
            return i18n_.tr(loc, "pc.bound", {{"nick", nick}, {"name", bare}});
        }

        return i18n_.tr(loc, "pc.usage");
    }

    // ─── .npc — NPC 角色卡（DiceNext 原创）───────────────────────────
    // NPC 是「群共享」的非玩家角色卡：录入属性后可通过 `.npc <名> <掷骰指令>` 代骰调用
    // 其属性（如 .npc 哥布林 ra 侦查）。存储：每个 NPC 用一个伪用户 id
    // `npc:<群>:<名>` 的默认卡，名册存群设置 npcRoster（JSON 数组）。
    static std::string npcUser(const std::string& groupId, const std::string& name) {
        return "npc:" + groupId + ":" + name;
    }
    std::vector<std::string> npcRoster(const Message& msg) const {
        std::vector<std::string> v;
        std::string s = getGroupSetting(msg, "npcRoster");
        if (!s.empty()) try { auto j = json::parse(s); if (j.is_array())
            for (auto& e : j) if (e.is_string()) v.push_back(e.get<std::string>()); } catch (...) {}
        return v;
    }
    void npcRosterSave(const Message& msg, const std::vector<std::string>& v) {
        json a = json::array(); for (auto& s : v) a.push_back(s);
        setGroupSetting(msg, "npcRoster", a.dump());
    }
    bool npcRosterHas(const Message& msg, const std::string& name) const {
        for (auto& n : npcRoster(msg)) if (n == name) return true; return false;
    }
    void npcRosterAdd(const Message& msg, const std::string& name) {
        if (npcRosterHas(msg, name)) return;
        auto v = npcRoster(msg); v.push_back(name); npcRosterSave(msg, v);
    }

    std::string handleNpc(Locale loc, const std::string& input, const Message& msg, ReplyContext& context) {
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "npc.group_only");
        const std::string args = npcRosterHas(msg, splitCommand(input).first) ? input : command_spacing::subcommand(input,
            {"new", "del", "rm", "clr", "show", "stat"});
        const std::string g = msg.targetId;
        const std::string nick = personName(msg);
        auto [subRaw, rest] = splitCommand(args);
        std::string sub = trim(subRaw);
        std::string subL = toLower(sub);

        if (sub.empty()) return i18n_.tr(loc, "npc.usage");

        if (subL == "list") {
            auto v = npcRoster(msg);
            if (v.empty()) return i18n_.tr(loc, "npc.empty");
            std::string items; for (auto& n : v) { if (!items.empty()) items += "、"; items += n; }
            return i18n_.tr(loc, "npc.list", {{"count", std::to_string(v.size())}, {"items", items}});
        }
        if (subL == "new") {
            std::string name = trim(rest);
            if (name.empty()) return i18n_.tr(loc, "npc.new_usage");
            if (npcRosterHas(msg, name)) return i18n_.tr(loc, "npc.exists", {{"name", name}});
            npcRosterAdd(msg, name);
            return i18n_.tr(loc, "npc.new", {{"nick", nick}, {"name", name}});
        }
        if (subL == "del" || subL == "rm") {
            std::string name = trim(rest);
            if (name.empty()) return i18n_.tr(loc, "npc.del_usage");
            auto v = npcRoster(msg);
            auto it = std::find(v.begin(), v.end(), name);
            if (it == v.end()) return i18n_.tr(loc, "npc.not_found", {{"name", name}});
            v.erase(it); npcRosterSave(msg, v);
            cards_.clear(npcUser(g, name), g);   // 连带清卡
            return i18n_.tr(loc, "npc.deleted", {{"nick", nick}, {"name", name}});
        }
        if (subL == "clr") {
            std::string name = trim(rest);
            if (name.empty()) return i18n_.tr(loc, "npc.clr_usage");
            if (!npcRosterHas(msg, name)) return i18n_.tr(loc, "npc.not_found", {{"name", name}});
            cards_.clear(npcUser(g, name), g);
            return i18n_.tr(loc, "npc.cleared", {{"nick", nick}, {"name", name}});
        }
        if (subL == "show" || subL == "stat") {
            std::string name = trim(rest);
            if (name.empty()) return i18n_.tr(loc, "npc.show_usage");
            if (!npcRosterHas(msg, name)) return i18n_.tr(loc, "npc.not_found", {{"name", name}});
            return renderCard(loc, npcUser(g, name), g, name);
        }

        // ".npc <名>"（无子指令）→ 显示该 NPC；".npc <名> <子指令>" → 以该 NPC 身份代骰。
        std::string name = sub;
        std::string body = trim(rest);
        if (body.empty()) {
            if (!npcRosterHas(msg, name)) return i18n_.tr(loc, "npc.not_found", {{"name", name}});
            return renderCard(loc, npcUser(g, name), g, name);
        }
        // 防递归：子指令不得再是 npc。
        if (toLower(splitCommand(body).first) == "npc") return i18n_.tr(loc, "npc.no_nest");
        // 首次以属性/指令引用即自动登记入名册（.npc 哥布林 st 力量50 直接可用）。
        npcRosterAdd(msg, name);
        return npcProxy(loc, msg, name, body, context);
    }

    /// 以 NPC 身份执行一条子指令（代骰）：构造透视消息（发送者=NPC 伪用户，卡作用域=本群），
    /// 重新走命令分发，从而复用 .st/.ra/.rc/.rdc/.r 等全部处理器读写该 NPC 的卡。
    std::string npcProxy(Locale loc, const Message& msg, const std::string& name, const std::string& sub, ReplyContext& context) {
        const std::string g = msg.targetId;
        Message pmsg = msg;
        pmsg.senderId = npcUser(g, name);
        pmsg.senderName = name;
        // 消息适配器会把操作者的群名片放在 extra.card；显示名解析时它优先于
        // senderName，若原样透传便会出现「NPC 标题 + 操作者人物卡」的混合回执。
        // 代理消息中的群名片应当就是该 NPC 本身。
        if (pmsg.extra.is_object()) pmsg.extra["card"] = name;
        pmsg.atList.clear();
        std::string prefix = commandPrefixes().empty() ? "." : commandPrefixes().front();
        pmsg.content = prefix + sub;
        context.select(pmsg);
        std::string out = dispatchMessage(pmsg, loc, context);
        if (out.empty()) return i18n_.tr(loc, "npc.sub_empty", {{"name", name}, {"sub", sub}});
        // 冠以「（NPC:名）」前缀，明确这是代 NPC 掷的
        return i18n_.tr(loc, "npc.proxy_note", {{"name", name}}) + out;
    }

    // ─── 卡片模板注册表（原版 CardTemp presets 的可扩展版）────────────────
    // 内置 COC7 pc/bg（原版 BuildCOC7/COC7_BG）+ card-templates/*.json 与
    // data/card-templates/*.json 追加（规则包可随包分发；同名 preset 覆盖）。
    // 值语法：默认=Dicexp（3d6*5）；"{牌堆名}"=从牌堆抽文本；"js:代码"=JS 表达式
    //（代码里 card["属性"] 可读当前卡的数字属性）。
    struct CardPresetItem { std::string attr, src; int kind; };   // 0=dicexp 1=deck文本 2=js
public:
    /// 卡模板 "js:" 表达式求值钩子（main.cpp 注入 jsMod.evalString）。
    void setJsEval(std::function<std::optional<std::string>(const std::string&)> f) { jsEval_ = std::move(f); }
private:

    const std::map<std::string, std::vector<CardPresetItem>>& cardPresets() const {
        if (cardPresetsLoaded_) return cardPresets_;
        cardPresetsLoaded_ = true;
        auto classify = [](const std::string& attr, const std::string& src) -> CardPresetItem {
            if (src.rfind("js:", 0) == 0) return {attr, src.substr(3), 2};
            if (src.size() > 2 && src.front() == '{' && src.back() == '}') return {attr, src.substr(1, src.size() - 2), 1};
            return {attr, src, 0};
        };
        // 内置 COC7（原版 CharacterCard.cpp:92 BuildCOC7 / COC7_BG）
        cardPresets_["pc"] = {
            {"\xe5\x8a\x9b\xe9\x87\x8f", "3d6*5", 0}, {"\xe4\xbd\x93\xe8\xb4\xa8", "3d6*5", 0},
            {"\xe4\xbd\x93\xe5\x9e\x8b", "2d6*5+30", 0}, {"\xe6\x95\x8f\xe6\x8d\xb7", "3d6*5", 0},
            {"\xe5\xa4\x96\xe8\xb2\x8c", "3d6*5", 0}, {"\xe6\x99\xba\xe5\x8a\x9b", "2d6*5+30", 0},
            {"\xe6\x84\x8f\xe5\xbf\x97", "3d6*5", 0}, {"\xe6\x95\x99\xe8\x82\xb2", "2d6*5+30", 0},
            {"\xe5\xb9\xb8\xe8\xbf\x90", "3d6*5", 0},
        };
        cardPresets_["bg"] = {
            {"\xe6\x80\xa7\xe5\x88\xab", "\xe6\x80\xa7\xe5\x88\xab", 1},
            {"\xe5\xb9\xb4\xe9\xbe\x84", "7d6+8", 0},
            {"\xe8\x81\x8c\xe4\xb8\x9a", "\xe8\xb0\x83\xe6\x9f\xa5\xe5\x91\x98\xe8\x81\x8c\xe4\xb8\x9a", 1},
            {"\xe4\xb8\xaa\xe4\xba\xba\xe6\x8f\x8f\xe8\xbf\xb0", "\xe4\xb8\xaa\xe4\xba\xba\xe6\x8f\x8f\xe8\xbf\xb0", 1},
            {"\xe6\x80\x9d\xe6\x83\xb3\xe4\xbf\xa1\xe5\xbf\xb5", "\xe6\x80\x9d\xe6\x83\xb3\xe4\xbf\xa1\xe5\xbf\xb5", 1},
            {"\xe9\x87\x8d\xe8\xa6\x81\xe4\xb9\x8b\xe4\xba\xba", "\xe9\x87\x8d\xe8\xa6\x81\xe4\xb9\x8b\xe4\xba\xba", 1},
            {"\xe6\x84\x8f\xe4\xb9\x89\xe9\x9d\x9e\xe5\x87\xa1\xe4\xb9\x8b\xe5\x9c\xb0", "\xe6\x84\x8f\xe4\xb9\x89\xe9\x9d\x9e\xe5\x87\xa1\xe4\xb9\x8b\xe5\x9c\xb0", 1},
            {"\xe5\xae\x9d\xe8\xb4\xb5\xe4\xb9\x8b\xe7\x89\xa9", "\xe5\xae\x9d\xe8\xb4\xb5\xe4\xb9\x8b\xe7\x89\xa9", 1},
            {"\xe7\x89\xb9\xe8\xb4\xa8", "\xe8\xb0\x83\xe6\x9f\xa5\xe5\x91\x98\xe7\x89\xb9\xe7\x82\xb9", 1},
        };
        // 文件模板：{"presets": {"名字": {"属性": "值", ...}}}
        for (const char* dir : {"card-templates", "data/card-templates"}) {
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec)) continue;
            for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
                if (ec || !e.is_regular_file() || e.path().extension() != ".json") continue;
                try {
                    std::ifstream f(e.path(), std::ios::binary);
                    nlohmann::json j = nlohmann::json::parse(std::string(
                        (std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()));
                    if (!j.contains("presets") || !j["presets"].is_object()) continue;
                    for (auto pit = j["presets"].begin(); pit != j["presets"].end(); ++pit) {
                        if (!pit.value().is_object()) continue;
                        std::vector<CardPresetItem> p;
                        for (auto ait = pit.value().begin(); ait != pit.value().end(); ++ait) {
                            if (ait.key().rfind("_", 0) == 0) continue;   // "_comment" 等注释键
                            if (ait.value().is_string()) p.push_back(classify(ait.key(), ait.value().get<std::string>()));
                        }
                        if (!p.empty()) cardPresets_[toLower(pit.key())] = std::move(p);
                    }
                    DICE_LOG_INFO("CardTemp: loaded presets from {}", u8str(e.path()));
                } catch (const std::exception& ex) {
                    DICE_LOG_WARN("CardTemp: parse {} failed: {}", u8str(e.path()), ex.what());
                }
            }
        }
        return cardPresets_;
    }

    // ─── .pc build/redo（原版 CharaCard::build/buildv，DiceEvent .pc build）────
    // 卡片模板 preset：Dicexp 属性（求值写卡，已有值跳过——原版语义）+ 文本属性（从
    // 牌堆抽取，存卡片 __meta.texts）+ JS 表达式。参数冒号分隔依次生成（原版 buildv），
    // 缺省 "pc"。redo = 先清卡再生成（原版 buildCard(reset=true)）。
    std::string pcBuild(Locale loc, const Message& msg, std::string para, bool redo) {
        if (coc7rRule(msg, "creation") && (trim(para).empty() || toLower(trim(para)) == "pc" || toLower(trim(para)) == "coc7r"))
            return coc7rGenerate(loc, msg, 1); // Free allocation: never overwrite an existing card with an arbitrary ordering.
        const std::string user = msg.senderId, group = cardScope(msg), nick = displayName(msg);
        if (cards_.cardLocked(user, group, "w")) return i18n_.tr(loc, "card.locked_w");
        if (redo) { cards_.clear(user, group); for (auto& [k, v] : cards_.getTexts(user, group)) cards_.setText(user, group, k, ""); }
        // buildv：冒号分隔多参数依次生成。
        std::vector<std::string> parts;
        {
            std::string p = trim(para); size_t q = 0;
            while (q <= p.size()) {
                size_t c = p.find(':', q);
                std::string s = toLower(trim(p.substr(q, c == std::string::npos ? std::string::npos : c - q)));
                if (!s.empty() && s != "coc7" && s != "coc") parts.push_back(s);   // 原版的模板类名
                if (c == std::string::npos) break; q = c + 1;
            }
            if (parts.empty()) parts.push_back("pc");
        }
        auto texts = cards_.getTexts(user, group);
        auto& reg = cardPresets();
        for (auto& part : parts) {
            auto pit = reg.find(part);
            if (pit == reg.end()) return i18n_.tr(loc, "pc.build_unknown", {{"para", part}});
            for (auto& it : pit->second) {
                std::string canon = CharacterCardStore::canonical(it.attr);
                if (it.kind == 1) {          // 牌堆文本
                    if (texts.count(canon)) continue;                       // 已有值跳过
                    auto d = deck_.drawFromDeck(it.src);
                    if (!d || d->empty()) continue;                         // 无此牌堆则跳过
                    cards_.setText(user, group, canon, *d);
                    texts[canon] = *d;
                } else if (it.kind == 2) {   // JS 表达式（原版 TextType::JavaScript）
                    if (cards_.getAttr(user, group, canon) || texts.count(canon)) continue;
                    if (!jsEval_) continue;
                    // 把当前卡的数字属性作为 card 对象传入（card["力量"] 可引用）。
                    nlohmann::json cj = nlohmann::json::object();
                    for (auto& [k, v] : cards_.getAttrs(user, group)) cj[k] = v;
                    std::string script = "(function(card){ return (" + it.src + "); })(" + cj.dump() + ")";
                    auto r = jsEval_(script);
                    if (!r || r->empty() || *r == "undefined" || *r == "null") continue;
                    // 整数结果入数字属性，其余入文本属性。
                    bool isNum = !r->empty() && ((*r)[0] == '-' ? r->size() > 1 : true);
                    for (size_t ci = ((*r)[0] == '-' ? 1 : 0); ci < r->size(); ++ci)
                        if (!std::isdigit((unsigned char)(*r)[ci])) { isNum = false; break; }
                    if (isNum) cards_.setAttr(user, group, canon, parseIntOr(*r, 0));
                    else { cards_.setText(user, group, canon, *r); texts[canon] = *r; }
                } else {                     // Dicexp
                    if (cards_.getAttr(user, group, canon)) continue;       // 已有值跳过（原版）
                    int v = 0;
                    if (auto res = rollFor(msg, it.src); res.ok()) v = res.modifiedTotal;
                    else continue;
                    cards_.setAttr(user, group, canon, v);
                }
            }
        }
        // 生成后展示整卡（数字属性 + 文本属性），对齐原版 strPcCardBuild 的 show(true)。
        auto attrs = cards_.getAttrs(user, group);
        std::vector<card_sheet::Item> items;
        appendNumericSheet(items, attrs, sheetMaxima(attrs, &msg, user, group));
        for (auto& [k, v] : cards_.getTexts(user, group)) {
            card_sheet::Item item;
            item.kind = card_sheet::Kind::kOther;
            item.literal = k + ":" + v;
            items.push_back(std::move(item));
        }
        std::string detail = renderSheet(loc, std::move(items), card_sheet::Mode::kFull);
        if (detail.empty()) detail = i18n_.tr(loc, "pc.build_empty");
        return i18n_.tr(loc, redo ? "pc.redo_done" : "pc.build_done", {{"nick", nick}, {"detail", detail}});
    }

    // ─── .draw / .deck / .gacha 牌堆 ─────────────────────────

    // ─── .rules 规则速查 (#46) ───────────────────────────────
    // 规则书存 rules/*.json：每文件一本，格式 {"name","aliases":[...],"entries":{词条:解释}}。
    // 懒加载并缓存。本地查询（原版是在线数据库，这里改为本地可扩展规则库）。
    void loadRules() const {
        if (rulesLoaded_) return;
        rulesLoaded_ = true;
        for (const char* dir : {"rules", "data/rules"}) {
            std::error_code ec;
            if (!std::filesystem::is_directory(dir, ec)) continue;
            for (auto& e : std::filesystem::directory_iterator(dir, ec)) {
                if (ec || !e.is_regular_file()) continue;
                if (e.path().extension() != ".json") continue;
                try {
                    std::ifstream f(e.path(), std::ios::binary);
                    std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                    json j = json::parse(body);
                    std::string book = j.value("name", u8str(e.path().stem()));
                    std::string bl = toLower(book);
                    if (j.contains("entries") && j["entries"].is_object())
                        for (auto& [k, v] : j["entries"].items())
                            if (v.is_string()) ruleBooks_[bl][k] = v.get<std::string>();
                    ruleAlias_[bl] = bl;
                    if (j.contains("aliases") && j["aliases"].is_array())
                        for (auto& a : j["aliases"]) if (a.is_string()) ruleAlias_[toLower(a.get<std::string>())] = bl;
                } catch (...) {}
            }
        }
    }
    /// Find an entry in a specific book (exact then substring). Returns {found, desc}.
    std::optional<std::string> lookupRule(const std::string& book, const std::string& item) const {
        auto bit = ruleBooks_.find(book);
        if (bit == ruleBooks_.end()) return std::nullopt;
        auto& entries = bit->second;
        auto eit = entries.find(item);
        if (eit != entries.end()) return eit->second;
        for (auto& [k, v] : entries) if (k.find(item) != std::string::npos) return v;   // 模糊
        return std::nullopt;
    }
    std::string handleRules(Locale loc, const std::string& args, const Message& msg) {
        loadRules();
        std::string a = trim(args);
        if (a.empty()) return i18n_.tr(loc, "rule.usage");
        auto [legacySub, legacyArg] = splitCommand(a);
        if (toLower(legacySub) == "set")
            return handleRuleSet(loc, legacyArg, msg);
        // 没有装规则书，或规则书里没有时，改查帮助文档里的规则词条。
        const auto documented = [&](const std::string& item) -> std::optional<std::string> {
            const auto entry = selectHelpExact(toLower(item), msg, loc);
            return entry ? std::optional(renderSelectedHelp(*entry, msg, loc)) : std::nullopt;
        };
        if (ruleBooks_.empty()) return documented(a).value_or(i18n_.tr(loc, "rule.no_books"));
        // book:item 形式（支持全角冒号）。
        std::string book, item;
        size_t cpos = a.find(':');
        if (cpos == std::string::npos) { size_t fc = a.find("\xef\xbc\x9a"); if (fc != std::string::npos) { cpos = fc; } }
        if (cpos != std::string::npos) {
            size_t seplen = (a[cpos] == ':') ? 1 : 3;
            book = toLower(trim(a.substr(0, cpos)));
            item = trim(a.substr(cpos + seplen));
        } else {
            item = a;
        }
        if (item.empty()) return i18n_.tr(loc, "rule.usage");
        // 解析书别名 → 实际书名。
        std::string resolvedBook;
        if (!book.empty()) { auto it = ruleAlias_.find(book); resolvedBook = (it != ruleAlias_.end()) ? it->second : book; }
        // 指定书 → 只查该书；否则先查房间默认书，再查全部。
        std::vector<std::string> order;
        if (!resolvedBook.empty()) order.push_back(resolvedBook);
        else {
            std::string roomBook = toLower(getGroupSetting(msg, "ruleBook"));
            if (!roomBook.empty()) { auto it = ruleAlias_.find(roomBook); order.push_back(it != ruleAlias_.end() ? it->second : roomBook); }
            for (auto& [b, _] : ruleBooks_) if (std::find(order.begin(), order.end(), b) == order.end()) order.push_back(b);
        }
        for (auto& b : order)
            if (auto d = lookupRule(b, item))
                return i18n_.tr(loc, "rule.result", {{"book", b}, {"item", item}, {"desc", *d}});
        if (resolvedBook.empty()) if (auto text = documented(item)) return *text;
        return i18n_.tr(loc, "rule.not_found", {{"item", item}});
    }
    std::string handleRuleSet(Locale loc, const std::string& args, const Message& msg) {
        if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "group.private");
        loadRules();
        std::string a = trim(args), al = toLower(a);
        if (a.empty() || al == "show") {
            std::string cur = getGroupSetting(msg, "ruleBook");
            return cur.empty() ? i18n_.tr(loc, "rule.book_none") : i18n_.tr(loc, "rule.book_show", {{"book", cur}});
        }
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        if (al == "clr" || al == "clear") { setGroupSetting(msg, "ruleBook", ""); return i18n_.tr(loc, "rule.book_cleared"); }
        auto it = ruleAlias_.find(al);
        if (it == ruleAlias_.end()) return i18n_.tr(loc, "rule.book_unknown", {{"book", a}});
        setGroupSetting(msg, "ruleBook", it->second);
        return i18n_.tr(loc, "rule.book_set", {{"book", it->second}});
    }

    // ─── 临时牌堆 / 内联随机（KP 跑团用，无需管理员）──────────
    /// Split "甲/乙/丙" into choices (accepts ASCII '/' and full-width '／'/'｜'/'|').
    static std::vector<std::string> splitChoices(const std::string& s) {
        static const std::vector<std::string> seps = {"/", "\xef\xbc\x8f", "|", "\xef\xbd\x9c"};
        std::vector<std::string> out;
        std::string cur = s;
        // Normalize all separators to ASCII '/'.
        for (const auto& sep : seps) if (sep != "/") {
            size_t p; while ((p = cur.find(sep)) != std::string::npos) cur.replace(p, sep.size(), "/");
        }
        size_t pos = 0;
        while (pos <= cur.size()) {
            size_t c = cur.find('/', pos);
            std::string tok = trim(cur.substr(pos, c == std::string::npos ? std::string::npos : c - pos));
            if (!tok.empty()) out.push_back(tok);
            if (c == std::string::npos) break;
            pos = c + 1;
        }
        return out;
    }
    std::string pickChoice(const std::vector<std::string>& items) {
        if (items.empty()) return "";
        int idx = engine_.roll("1d" + std::to_string(items.size())).modifiedTotal - 1;
        if (idx < 0 || idx >= static_cast<int>(items.size())) idx = 0;
        return items[idx];
    }
    json getTempDecks(const Message& msg) const {
        std::string s = getGroupSetting(msg, "tempDecks");
        if (!s.empty()) try { auto j = json::parse(s); if (j.is_object()) return j; } catch (...) {}
        return json::object();
    }
    void saveTempDecks(const Message& msg, const json& j) { setGroupSetting(msg, "tempDecks", j.dump()); }
    /// Hide `_`-prefixed deck metadata keys in the list? config dice/deck_hide_underscore (default true).
    bool deckHideUnderscore(const Message& msg) const {
        return diceSettingsFor(msg).value("deck_hide_underscore", true);
    }

    /// `.draw list|keys|search|desc|reload`；有同名牌堆时仍是抽牌。
    std::optional<std::string> deckLookup(Locale loc, const Message& msg, const std::string& text) {
        const auto [word, rest] = splitCommand(text);
        const auto verb = toLower(word);
        if ((verb != "list" && verb != "keys" && verb != "search" && verb != "desc" && verb != "help" && verb != "reload") || hasDeck(msg, text))
            return std::nullopt;
        if (verb == "help") return i18n_.tr(loc, "help.topic.deck");
        if (verb == "list" && (rest.empty() || isAllDigits(rest))) return tryHandleDeck(loc, msg, "deck list " + rest);
        if (verb == "reload") {
            if (!isMaster(msg)) return i18n_.tr(loc, "gate.not_master");
            deck_.reload({"decks", "data/decks"});
            return i18n_.tr(loc, "deck.reloaded", {{"count", std::to_string(deck_.deckCount())}});
        }
        const bool hide = deckHideUnderscore(msg);
        const auto decks = deck_.deckNames(hide);
        if (verb == "desc") {
            const auto name = deck_.key(rest);
            if (!name) return i18n_.tr(loc, "deck.no_deck", {{"name", rest}});
            const auto source = deck_.getSourceInfo(*name).value_or(CardDeck::SourceInfo{});
            const auto info = deck_.fileInfo(source);
            std::string out = i18n_.tr(loc, "deck.desc", {{"name", *name}, {"count", std::to_string(deck_.entries(*name)->size())},
                {"file", source.filename.empty() ? "-" : source.filename}});
            for (const auto& [label, value] : {std::pair{"deck.desc_title", info.title}, {"deck.desc_author", info.author},
                    {"deck.desc_version", info.version}, {"deck.desc_brief", info.brief}})
                if (!value.empty()) out += "\n" + i18n_.tr(loc, label, {{"text", value}});
            return out;
        }
        std::vector<std::string> hits;
        const auto wanted = toLower(rest);
        for (const auto& name : decks) {
            // keys：同一个牌堆文件里的全部牌堆；search：名字里含有该词的牌堆。
            const auto subject = verb == "search" ? name : deck_.getSourceFile(name);
            if (wanted.empty() || toLower(subject).find(wanted) != std::string::npos
                || (verb == "keys" && deck_.has(rest) && subject == deck_.getSourceFile(rest))) hits.push_back(name);
        }
        if (hits.empty()) return i18n_.tr(loc, "deck.no_deck", {{"name", rest}});
        std::string list;
        for (size_t i = 0; i < hits.size() && i < 60; ++i) list += (i ? "、" : "") + hits[i];
        if (hits.size() > 60) list += " …";
        return i18n_.tr(loc, "deck.found", {{"count", std::to_string(hits.size())}, {"list", list}});
    }

    std::optional<std::string> tryHandleDraw(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("draw", 0) != 0) return std::nullopt;
        bool hidden = cmd.size() > 4 && (cmd[4] == 'h' || cmd[4] == 'H');
        std::string rest = trim(cmd.substr(hidden ? 5 : 4));
        // `.draw _牌堆`：原版的另一种暗抽写法。
        while (!rest.empty() && rest[0] == '_') { hidden = true; rest = trim(rest.substr(1)); }
        auto deliver = [&](const std::string& deckName, const std::string& value, int count) {
            std::string out = i18n_.tr(loc, "deck.result",
                {{"nick", displayName(msg)}, {"name", deckName}, {"res", value}});
            if (!hidden) return out;
            sendPrivate(msg, out, msg);
            return i18n_.tr(loc, "deck.hidden", {{"nick", displayName(msg)}, {"cnt", std::to_string(count)}});
        };
        // optional leading count: ".draw3 牌堆" or ".draw 牌堆"
        int times = 1;
        { size_t i = 0; std::string num; while (i < rest.size() && std::isdigit((unsigned char)rest[i])) num += rest[i++];
          if (!num.empty()) { times = parseIntOr(num, 1); rest = trim(rest.substr(rest.compare(i, 1, "#") == 0 ? i + 1 : i)); } }   // 3#牌堆
        std::string name = trim(rest);
        if (auto listing = deckLookup(loc, msg, name)) return *listing;
        // `.draw 牌堆 3`：数量也可以写在后面。
        if (const size_t space = name.find_last_of(' '); space != std::string::npos && isAllDigits(name.substr(space + 1))
            && !hasDeck(msg, name)) {
            times = parseIntOr(name.substr(space + 1), 1);
            name = trim(name.substr(0, space));
        }
        times = (std::clamp)(times, 1, 50);

        // 内联随机：.draw 甲/乙/丙 → 直接随机选一（跑团临时随机，无需建堆）。
        if (name.find('/') != std::string::npos || name.find("\xef\xbc\x8f") != std::string::npos
            || name.find("\xef\xbd\x9c") != std::string::npos) {
            auto items = splitChoices(name);
            if (items.size() < 2) return i18n_.tr(loc, "deck.inline_usage");
            std::string res;
            for (int i = 0; i < times; ++i) { if (i) res += "\n"; res += pickChoice(items); }
            return deliver(i18n_.tr(loc, "deck.inline_name"), res, times);
        }

        if (name.empty()) {   // 无牌堆名 → 用本群默认牌堆（.deck set 设定）
            if (msg.type != MessageType::kPrivate) name = getGroupSetting(msg, "defaultDeck");
            if (name.empty()) return i18n_.tr(loc, "deck.usage");
        }

        // Explicit Session decks are a separate, depleting layer. Keep Next's
        // pre-existing group temp decks below this layer with replacement.
        bool deckNotice = false;
        if (auto result = drawSessionDeck(msg, name, loc, times, &deckNotice)) return deckNotice ? *result : deliver(name, *result, times);

        // 本群临时牌堆优先于文件牌堆。
        if (msg.type != MessageType::kPrivate) {
            json td = getTempDecks(msg);
            if (td.contains(name) && td[name].is_array() && !td[name].empty()) {
                std::vector<std::string> items;
                for (auto& e : td[name]) if (e.is_string()) items.push_back(e.get<std::string>());
                std::string res;
                for (int i = 0; i < times; ++i) { if (i) res += "\n"; res += pickChoice(items); }
                return deliver(name, res, times);
            }
        }

        if (!deck_.has(name)) {
            // 模糊查找：在文件牌堆 + 本群临时牌堆名里找前缀/子串匹配。
            std::vector<std::string> cands = deck_.deckNames();
            if (msg.type != MessageType::kPrivate) {
                json td = getTempDecks(msg);
                if (td.is_object()) for (auto& [k, v] : td.items()) cands.push_back(k);
            }
            auto hits = fuzzyFind(name, cands);
            if (hits.size() == 1) {
                name = hits[0];   // 唯一匹配 → 用它继续往下抽
            } else if (hits.size() > 1) {
                std::string list;
                for (auto& c : hits) { if (!list.empty()) list += "\xe3\x80\x81"; list += c; }   // 、
                return i18n_.tr(loc, "deck.ambiguous", {{"name", name}, {"list", list}});
            } else {
                return i18n_.tr(loc, "deck.no_deck", {{"name", name}});
            }
            // 模糊命中的若是临时牌堆，走临时牌堆抽取。
            if (msg.type != MessageType::kPrivate) {
                json td = getTempDecks(msg);
                if (td.contains(name) && td[name].is_array() && !td[name].empty()) {
                    std::vector<std::string> items;
                    for (auto& e : td[name]) if (e.is_string()) items.push_back(e.get<std::string>());
                    std::string res;
                    for (int i = 0; i < times; ++i) { if (i) res += "\n"; res += pickChoice(items); }
                    return deliver(name, res, times);
                }
            }
        }

        const auto cards = deck_.drawCards(name, times).value_or(std::vector<std::string>{});
        std::string res;
        for (size_t i = 0; i < cards.size(); ++i) res += (i ? "\n" : "") + cards[i];
        std::string out = deliver(name, res, static_cast<int>(cards.size()));
        if (static_cast<int>(cards.size()) < times)
            out += "\n" + i18n_.tr(loc, "deck.all_drawn", {{"name", name}, {"count", std::to_string(cards.size())}});
        return out;
    }

    /// 有没有叫这个名字的牌堆：本团或本群的不放回牌堆、本群临时牌堆、文件牌堆。
    bool hasDeck(const Message& msg, const std::string& name) {
        if (deck_.has(name)) return true;
        if (msg.type == MessageType::kPrivate) return false;
        if (getTempDecks(msg).contains(name)) return true;
        std::lock_guard<std::mutex> lock(gameSessionMutex());
        json decks; std::string error;
        return sessionDecksOpen(msg) && sessionDecks(msg, decks, error) && !session_deck::findName(decks, name).empty();
    }

    std::string handleSessionDeck(Locale loc, const Message& msg, const std::string& args) {
        if (msg.type != MessageType::kGroup) return i18n_.tr(loc, "deck.default_group_only");
        auto [verb, tail] = splitCommand(trim(args)); verb = toLower(verb);
        const bool listing = verb.empty() || verb == "list" || verb == "show" || verb == "rest";
        const bool creating = verb == "new" || verb == "from" || verb == "set" || verb == "range" || verb == "members";
        const bool removing = verb == "del" || verb == "rm";
        if (!listing && !creating && !removing && verb != "reset" && verb != "wash" && verb != "clr" && verb != "clear")
            return i18n_.tr(loc, "deck.session_usage") + "\n" + i18n_.tr(loc, "deck.session_generators");
        std::string name = trim(tail), error; json created;
        if (creating) {
            {
                std::lock_guard<std::mutex> lock(gameSessionMutex());
                if (!sessionDecksOpen(msg)) return i18n_.tr(loc, "game.void_here", {{"nick", displayName(msg)}});
                if (!mayEditSessionDecks(msg)) return i18n_.tr(loc, "game.not_master", {{"nick", displayName(msg)}});
            }
            auto parts = splitCommand(name); name = parts.first;
            if (name.empty() || name.size() > 256 || (parts.second.empty() && verb != "members")
                || (verb == "members" && !parts.second.empty())) return i18n_.tr(loc, "deck.session_usage") + "\n" + i18n_.tr(loc, "deck.session_generators");
            std::vector<std::string> cards;
            const bool literal = verb == "range" || verb == "members";
            if (verb == "range") {
                cards = session_deck::rangeCards(parts.second, error);
                if (cards.empty()) return i18n_.tr(loc, "deck.session_invalid", {{"reason", error}});
            } else if (verb == "members") {
                const auto adapter = adapters_.getAdapter(msg.adapterId);
                if (!adapter || adapter->platform() != msg.platform || !adapter->isConnected())
                    return i18n_.tr(loc, "deck.session_invalid", {{"reason", "当前适配器账号不可用"}});
                const auto members = adapter->getGroupMemberList(msg.targetId);
                if (members.empty()) {
                    adapter->refreshMembers(msg.targetId);
                    return i18n_.tr(loc, "deck.session_invalid", {{"reason", "群成员缓存尚未就绪，已请求当前账号刷新，请稍后重试"}});
                }
                if (members.size() > session_deck::maxCards)
                    return i18n_.tr(loc, "deck.session_invalid", {{"reason", "当前账号无法提供有效群成员列表，请待成员缓存就绪后重试"}});
                std::set<std::string> seen;
                for (const auto& member : members) if (!member.empty() && seen.insert(member).second) {
                    const auto nick = adapter->cachedUserName(member, msg.targetId);
                    cards.push_back(nick.empty() ? member : session_deck::memberLabel(nick) + "(" + member + ")");
                }
            } else if (verb == "new") cards = splitChoices(parts.second);
            else {
                const auto source = trim(parts.second);
                const auto snapshot = !source.empty() && source[0] != '_' ? deck_.entries(source) : std::nullopt;
                if (!snapshot) return i18n_.tr(loc, "deck.no_deck", {{"name", source}});
                cards = *snapshot;
            }
            // This may expand a weight's [dice]/help references: no game/storage
            // lock may be held while invoking the public deck formatter.
            created = session_deck::create(cards, [this](const auto& text) { return deck_.expandText(text); }, error, literal);
            if (!created.is_object()) return i18n_.tr(loc, "deck.session_invalid", {{"reason", error}});
        }
        std::lock_guard<std::mutex> lock(gameSessionMutex());
        if (!sessionDecksOpen(msg)) return i18n_.tr(loc, "game.void_here", {{"nick", displayName(msg)}});
        if (!listing && !mayEditSessionDecks(msg))
            return i18n_.tr(loc, "game.not_master", {{"nick", displayName(msg)}});
        if (verb == "clr" || verb == "clear") return i18n_.tr(loc,
            saveSessionDecks(msg, json::object()) ? "deck.session_cleared" : "deck.session_save_failed");
        json decks;
        if (!sessionDecks(msg, decks, error)) return i18n_.tr(loc, "deck.session_invalid", {{"reason", error}});
        auto key = session_deck::findName(decks, name);
        if (listing) {
            if (decks.empty()) return i18n_.tr(loc, "deck.session_none");
            if (!name.empty() && key.empty()) return i18n_.tr(loc, "deck.no_deck", {{"name", name}});
            std::string lines;
            for (const auto& [entry, data] : decks.items()) if (name.empty() || entry == key) {
                if (!lines.empty()) lines += '\n';
                lines += i18n_.tr(loc, "deck.session_state", {{"name", entry}, {"left", data["size"].dump()},
                    {"total", std::to_string(data["idxs"].size())}});
                if (!name.empty()) if (const auto rest = session_deck::remaining(data); !rest.empty()) lines += "\n" + rest;
            }
            return lines;
        }
        if (creating) {
            if (key.empty() && decks.size() >= session_deck::maxDecks) return i18n_.tr(loc, "deck.session_full");
            if (key.empty()) key = name;
            decks[key] = std::move(created);
            if (!session_deck::validCollection(decks, error)) return i18n_.tr(loc, "deck.session_invalid", {{"reason", error}});
        } else {
            if (key.empty()) return i18n_.tr(loc, "deck.no_deck", {{"name", name}});
            if (removing) decks.erase(key);
            else if (!session_deck::reset(decks[key], error)) return i18n_.tr(loc, "deck.session_invalid", {{"reason", error}});
        }
        if (!saveSessionDecks(msg, decks)) return i18n_.tr(loc, "deck.session_save_failed");
        return i18n_.tr(loc, removing ? "deck.session_deleted" : creating ? "deck.session_created" : "deck.session_reset", {{"name", key}});
    }

    /// 原版 `.deck` 的写法换成 `.deck session …`；不是原版写法时返回空。
    ///   .deck new 名称=甲|乙 / .deck new 甲|乙（名称为 new）
    ///   .deck set 名称=牌堆|群成员|range 1 10 / .deck set 群成员|range 1 10
    ///   .deck show|reset|del 名称（已有的不放回牌堆）
    std::string legacyDeckArguments(const Message& msg, const std::string& verb, const std::string& args) {
        if (msg.type != MessageType::kGroup || args.empty()) return {};
        const size_t equals = args.find('=');
        const std::string name = trim(args.substr(0, equals));
        const std::string source = equals == std::string::npos ? std::string() : trim(args.substr(equals + 1));
        if (verb == "new") {
            if (equals != std::string::npos)
                return name.empty() || name.find(' ') != std::string::npos || source.empty() ? std::string() : "new " + name + " " + source;
            const std::string first = splitCommand(args).first;
            return first.find('|') != std::string::npos ? "new new " + args : std::string();
        }
        if (verb == "set") {
            const std::string cited = equals == std::string::npos ? args : source;
            const auto [word, tail] = splitCommand(cited);
            const std::string key = toLower(word);
            std::string target = equals == std::string::npos ? word : name;
            if (target.empty() || target.find(' ') != std::string::npos) return {};
            if (key == "range" && !tail.empty()) return "range " + target + " " + tail;
            if ((key == "member" || key == "群成员" || key == "群成員") && tail.empty()) return "members " + target;
            return equals == std::string::npos || cited.empty() ? std::string() : "from " + target + " " + cited;
        }
        if (verb == "show" || verb == "reset" || verb == "del") {
            std::lock_guard<std::mutex> lock(gameSessionMutex());
            json decks; std::string error;
            if (sessionDecksOpen(msg) && sessionDecks(msg, decks, error) && !session_deck::findName(decks, args).empty())
                return (verb == "show" ? "rest" : verb) + " " + args;
        }
        return {};
    }

    std::optional<std::string> tryHandleDeck(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("deck", 0) != 0) return std::nullopt;
        std::string rest = trim(cmd.substr(4)), restL = toLower(rest);
        const auto [namespaceWord, namespaceArgs] = splitCommand(rest);
        if (toLower(namespaceWord) == "session") return handleSessionDeck(loc, msg, namespaceArgs);
        if (const std::string legacy = legacyDeckArguments(msg, toLower(namespaceWord), namespaceArgs); !legacy.empty())
            return handleSessionDeck(loc, msg, legacy);

        // .deck set/default <name> — 设置/查看本群默认牌堆（牌堆Pro：设默认）
        if (restL.rfind("set", 0) == 0 || restL.rfind("default", 0) == 0) {
            size_t kw = (restL.rfind("set", 0) == 0) ? 3 : 7;
            std::string name = trim(rest.substr(kw));
            if (name.empty()) {
                std::string cur = (msg.type != MessageType::kPrivate) ? getGroupSetting(msg, "defaultDeck") : "";
                return cur.empty() ? i18n_.tr(loc, "deck.default_none")
                                   : i18n_.tr(loc, "deck.default_show", {{"name", cur}});
            }
            if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "deck.default_group_only");
            if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
            if (!deck_.has(name)) return i18n_.tr(loc, "deck.no_deck", {{"name", name}});
            setGroupSetting(msg, "defaultDeck", name);
            return i18n_.tr(loc, "deck.default_set", {{"name", name}});
        }
        // .deck clr — 清除本群默认牌堆
        if (restL == "clr" || restL == "clear") {
            if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "deck.default_group_only");
            if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
            setGroupSetting(msg, "defaultDeck", "");
            std::lock_guard<std::mutex> lock(gameSessionMutex());
            json decks; std::string error;
            if (sessionDecksOpen(msg) && sessionDecks(msg, decks, error) && !decks.empty() && saveSessionDecks(msg, json::object()))
                return i18n_.tr(loc, "deck.default_cleared") + "\n" + i18n_.tr(loc, "deck.session_cleared");
            return i18n_.tr(loc, "deck.default_cleared");
        }
        // .deck new <名> 项1/项2/… — 任何人（含 KP，无需管理员）可建本群临时牌堆
        if (restL.rfind("new", 0) == 0 || restL.rfind("add", 0) == 0) {
            if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "deck.default_group_only");
            auto [nm, content] = splitCommand(trim(rest.substr(3)));
            auto items = splitChoices(content);
            if (nm.empty() || items.empty()) return i18n_.tr(loc, "deck.temp_usage");
            json td = getTempDecks(msg);
            json arr = json::array(); for (auto& it : items) arr.push_back(it);
            td[nm] = arr; saveTempDecks(msg, td);
            return i18n_.tr(loc, "deck.temp_new", {{"name", nm}, {"count", std::to_string(items.size())}});
        }
        // .deck del <名> — 删除本群临时牌堆（建者或管理员）
        if (restL.rfind("del", 0) == 0 || restL.rfind("rm", 0) == 0) {
            if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "deck.default_group_only");
            size_t kw = (restL.rfind("del", 0) == 0) ? 3 : 2;
            std::string nm = trim(rest.substr(kw));
            json td = getTempDecks(msg);
            if (nm.empty() || !td.contains(nm)) return i18n_.tr(loc, "deck.no_deck", {{"name", nm}});
            td.erase(nm); saveTempDecks(msg, td);
            return i18n_.tr(loc, "deck.temp_del", {{"name", nm}});
        }

        for (const std::string verb : {"list", "search", "keys", "desc", "reload", "help"})
            if (toLower(namespaceWord) == verb && !(verb == "list" && (namespaceArgs.empty() || isAllDigits(namespaceArgs))))
                return deckLookup(loc, msg, rest).value_or(i18n_.tr(loc, "help.topic.deck"));

        // 列表：文件牌堆（可隐藏 `_` 元数据键与未导出的牌堆）+ 本群临时牌堆。
        constexpr size_t pageSize = 40;
        std::vector<std::string> names = deck_.deckNames(deckHideUnderscore(msg));
        if (msg.type != MessageType::kPrivate) {
            const json td = getTempDecks(msg);
            for (auto it = td.begin(); it != td.end(); ++it) names.push_back(it.key() + i18n_.tr(loc, "deck.temp_tag"));
        }
        const size_t total = names.size(), pages = (total + pageSize - 1) / pageSize;
        if (total == 0) return i18n_.tr(loc, "deck.empty");
        const std::string pageText = trim(restL.starts_with("list") ? rest.substr(4) : rest);
        const size_t page = (std::clamp)(static_cast<size_t>(isAllDigits(pageText) ? parseIntOr(pageText, 1) : 1), size_t(1), pages);
        std::string list;
        for (size_t i = (page - 1) * pageSize; i < total && i < page * pageSize; ++i) list += (list.empty() ? "" : "\n") + names[i];   // 一行一条
        if (pages > 1) list += "\n" + i18n_.tr(loc, "deck.page", {{"page", std::to_string(page)}, {"pages", std::to_string(pages)}});
        std::string own;   // 本团或本群的不放回牌堆列在最前
        if (msg.type == MessageType::kGroup) {
            std::lock_guard<std::mutex> lock(gameSessionMutex());
            json decks; std::string error;
            if (sessionDecksOpen(msg) && sessionDecks(msg, decks, error))
                for (const auto& [name, data] : decks.items())
                    own += i18n_.tr(loc, "deck.session_state", {{"name", name}, {"left", data["size"].dump()},
                        {"total", std::to_string(data["idxs"].size())}}) + "\n";
        }
        return own + i18n_.tr(loc, "deck.list", {{"count", std::to_string(total)}, {"list", list}});
    }

    std::optional<std::string> tryHandleGacha(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("gacha", 0) != 0) return std::nullopt;
        std::string name = trim(cmd.substr(5));
        if (name.empty()) name = "gacha";
        if (!deck_.has(name)) return i18n_.tr(loc, "deck.no_deck", {{"name", name}});
        auto card = deck_.drawFromDeck(name);
        return i18n_.tr(loc, "deck.result",
            {{"nick", displayName(msg)}, {"name", name}, {"res", card.value_or("")}});
    }

    std::string handleMod(Locale loc, const std::string& args, const Message& msg) {
        // 原版 `.mod` 整组命令要求 trusted>=4；它会改变全局运行态，不能下放给普通群管。
        if (!isMaster(msg) && senderTrust(msg) < 4) return i18n_.tr(loc, "gate.no_perm");
        if (!modProvider_) return i18n_.tr(loc, "mod.unavailable");
        std::string a = trim(args);
        auto [subRaw, argRaw] = splitCommand(a);
        std::string sub = toLower(trim(subRaw));
        std::string arg = trim(argRaw);
        auto mods = modProvider_();
        auto findMod = [&](const std::string& query) -> const ModEntry* {
            const std::string q = toLower(trim(query));
            for (const auto& m : mods)
                if (toLower(m.name) == q || (!m.title.empty() && toLower(m.title) == q)) return &m;
            return nullptr;
        };
        if (sub.empty() || sub == "list") {
            if (mods.empty()) return i18n_.tr(loc, "mod.empty");
            std::string list;
            for (size_t i = 0; i < mods.size(); ++i) {
                const auto& m = mods[i];
                if (!list.empty()) list += "\n";
                list += std::to_string(i + 1) + ". " + (m.title.empty() || m.title == m.name
                    ? m.name : m.title + "/" + m.name) + (m.enabled ? " √" : " ×");
            }
            return i18n_.tr(loc, "mod.list", {{"count", std::to_string(mods.size())}, {"list", list}});
        }

        // 同时接受 `.mod on 名称` 与旧版 `.mod 名称 on`。
        std::string action = sub, name = arg;
        if (sub != "on" && sub != "off" && sub != "info" && sub != "detail"
            && sub != "reload" && sub != "del" && sub != "delete"
            && sub != "get" && sub != "update" && sub != "reinstall") {
            auto [legacyActionRaw, unused] = splitCommand(arg);
            (void)unused;
            const std::string legacyAction = toLower(trim(legacyActionRaw));
            if (legacyAction == "on" || legacyAction == "off") { action = legacyAction; name = trim(subRaw); }
        }

        if (action == "on" || action == "off" || action == "reload" || action == "del" || action == "delete") {
            if (name.empty()) return i18n_.tr(loc, "mod.name_empty");
            const ModEntry* found = findMod(name);
            if (!found) return i18n_.tr(loc, "mod.not_found", {{"name", name}});
            const std::string canonical = found->name;
            if ((action == "on" && found->enabled) || (action == "off" && !found->enabled))
                return i18n_.tr(loc, action == "on" ? "mod.already_on" : "mod.already_off", {{"name", found->title.empty() ? found->name : found->title}});
            std::string error;
            const std::string op = action == "del" ? "delete" : action;
            if (!modAction_ || !modAction_(op, canonical, error))
                return i18n_.tr(loc, "mod.failed", {{"name", canonical}, {"error", error.empty() ? "unknown" : error}});
            const char* key = op == "on" ? "mod.enabled" : op == "off" ? "mod.disabled"
                              : op == "reload" ? "mod.reloaded" : "mod.deleted";
            return i18n_.tr(loc, key, {{"name", found->title.empty() ? found->name : found->title}});
        }
        if (action == "info" || action == "detail") {
            if (name.empty()) return i18n_.tr(loc, "mod.name_empty");
            const ModEntry* found = findMod(name);
            if (!found) return i18n_.tr(loc, "mod.not_found", {{"name", name}});
            std::string base = i18n_.tr(loc, "mod.info", {
                {"name", found->title.empty() ? found->name : found->title}, {"id", found->name},
                {"version", found->version.empty() ? "-" : found->version},
                {"author", found->author.empty() ? "-" : found->author},
                {"brief", found->brief.empty() ? "-" : found->brief},
                {"state", i18n_.tr(loc, found->enabled ? "plugin.state.on" : "plugin.state.off")}});
            if (action == "detail") base += "\n" + i18n_.tr(loc, "mod.detail", {
                {"replies", std::to_string(found->replies)}, {"scripts", std::to_string(found->scripts)},
                {"events", std::to_string(found->events)}, {"rules", found->ruleCompat ? "1" : "0"}});
            return base;
        }
        if (action == "get" || action == "update" || action == "reinstall") return i18n_.tr(loc, "mod.web_admin");
        return i18n_.tr(loc, "mod.usage");
    }


    // ─── User settings (.nn nickname, .set default dice) ─────

    std::string personalDefaultDice(const Message& msg) const {
        auto explicitValue = getUserSetting(msg, "defaultDice");
        if (!explicitValue.empty()) return explicitValue;
        auto value = cards_.getValueByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)), "__DefaultDice");
        if (value && value->is_number_integer()) {
            const auto face = value->get<long long>();
            if (face > 0 && face <= 1000000) return std::to_string(face);
        }
        auto* st = db_.getStorage();
        if (st && !cardScope(msg).empty()) {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<UserSettingRow>(orm::where(orm::c(&UserSettingRow::userId) == msg.senderId
                and orm::c(&UserSettingRow::groupId) == std::string()
                and orm::c(&UserSettingRow::key) == std::string("defaultDice")));
            if (!rows.empty()) return rows.front().value;
        }
        return {};
    }

    std::string getUserSetting(const Message& msg, const std::string& key) const {
        auto* st = db_.getStorage();
        if (!st) return "";
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<UserSettingRow>(
                orm::where(orm::c(&UserSettingRow::userId) == msg.senderId
                    and orm::c(&UserSettingRow::groupId) == cardScope(msg)
                    and orm::c(&UserSettingRow::key) == key));
            if (!rows.empty()) return rows.front().value;
            if (key == "nick" && !cardScope(msg).empty()) {
                rows = st->get_all<UserSettingRow>(orm::where(orm::c(&UserSettingRow::userId) == msg.senderId
                    and orm::c(&UserSettingRow::groupId) == std::string()
                    and orm::c(&UserSettingRow::key) == key));
                if (!rows.empty()) return rows.front().value;
            }
        } catch (...) {}
        return "";
    }
    void setUserSetting(const Message& msg, const std::string& key, const std::string& value) {
        auto* st = db_.getStorage();
        if (!st) return;
        try {
            namespace orm = sqlite_orm;
            auto rows = st->get_all<UserSettingRow>(
                orm::where(orm::c(&UserSettingRow::userId) == msg.senderId
                    and orm::c(&UserSettingRow::groupId) == cardScope(msg)
                    and orm::c(&UserSettingRow::key) == key));
            if (rows.empty()) {
                UserSettingRow r;
                r.userId = msg.senderId; r.groupId = cardScope(msg); r.key = key; r.value = value;
                st->insert(r);
            } else { auto r = rows.front(); r.value = value; st->update(r); }
        } catch (...) {}
    }
    /// `.nn clr`：清除在所有群和私聊中的称呼。
    void clearAllNicknames(const std::string& user) {
        auto* st = db_.getStorage();
        if (!st) return;
        try {
            namespace orm = sqlite_orm;
            st->remove_all<UserSettingRow>(orm::where(orm::c(&UserSettingRow::userId) == user
                and orm::c(&UserSettingRow::key) == std::string("nick")));
        } catch (...) { DICE_LOG_EXCEPTION("clearing nicknames"); }
    }
    void clearUserSetting(const Message& msg, const std::string& key) {
        auto* st = db_.getStorage();
        if (!st) return;
        try {
            namespace orm = sqlite_orm;
            st->remove_all<UserSettingRow>(
                orm::where(orm::c(&UserSettingRow::userId) == msg.senderId
                    and orm::c(&UserSettingRow::groupId) == cardScope(msg)
                    and orm::c(&UserSettingRow::key) == key));
        } catch (...) {}
    }

    /// Best-known display name for a user id (used for 代骰 perspective): the
    /// cached player-profile nickname, else the id itself. QQ Official never
    /// exposes a private OpenID/virtual QQ number as a display name.
public:   // 供 main.cpp 的戳一戳等事件解析昵称（getMembers 不可用时回退到记录的昵称）。
    std::string lookupNick(const std::string& platform, const std::string& userId) const {
        auto* st = db_.getStorage();
        if (st) {
            try {
                namespace orm = sqlite_orm;
                auto rows = st->get_all<PlayerProfileRow>(
                    orm::where(orm::c(&PlayerProfileRow::platform) == platform
                        and orm::c(&PlayerProfileRow::userId) == userId), orm::limit(1));
                if (!rows.empty() && !rows.front().nickname.empty()) return rows.front().nickname;
            } catch (...) {}
        }
        return platform == "qq_official" ? std::string("用户") : userId;
    }

    // ─── Bot self-name / self-call (原版 strSelfName / strSelfCall) ──────
    // {self} 在回执中是「自称」，重定向链: {self} → strSelfCall → strSelfName。
    // strSelfName 为空时回落到适配器登录昵称，再回落到「骰娘」。系统级配置，存
    // config（dice/self_name, dice/self_call），可 .strSelfName/.strSelfCall 设定。
    std::string resolveSelfName(const Message& msg) const {
        std::string n = cfg_.get<std::string>("dice/self_name", std::string());
        if (!n.empty()) return n;
        if (auto a = adapters_.getAdapter(msg.adapterId)) {
            std::string ln = a->getLoginName();
            if (!ln.empty()) return ln;
        }
        return "\xe9\xaa\xb0\xe5\xa8\x98";   // 骰娘
    }
    std::string resolveSelfCall(const Message& msg) const {
        std::string c = cfg_.get<std::string>("dice/self_call", std::string());
        return c.empty() ? resolveSelfName(msg) : c;   // strSelfCall 默认 = &strSelfName
    }
public:
    /// Final-pass substitution of self tokens in a finished reply (原版 {self} 等）.
    // 分段发送：QQ 有单条文字上限，过长回复按宽度切成多段（ASCII=1/CJK=2，默认600=约300汉字，
    // 夹[100,1000]）。优先在换行处分段，尽量不把一行拆两段；单行超长才硬切（码点边界）。
    // 分段软断点：pos 处（刚消费完的字符之后）是否紧跟在句读/收尾符号后，适合在此断行，
    // 避免把一句话拦腰截断（#长文分段优化）。
    static bool isSoftBreak(const std::string& s, size_t pos) {
        if (pos == 0 || pos > s.size()) return false;
        char last = s[pos - 1];
        if (last == ' ' || last == '.' || last == '!' || last == '?' ||
            last == ';' || last == ',' || last == ')' || last == ']') return true;
        if (pos >= 3) {
            std::string ch = s.substr(pos - 3, 3);
            static const char* brk[] = {
                "\xe3\x80\x82", "\xe3\x80\x81", "\xe2\x80\xa6",                  // 。、…
                "\xef\xbc\x81", "\xef\xbc\x9f", "\xef\xbc\x9b", "\xef\xbc\x8c",  // ！？；，
                "\xef\xbc\x89", "\xef\xbc\x9a", "\xe3\x80\x8d", "\xe3\x80\x8f"   // ）：」』
            };
            for (auto* b : brk) if (ch == b) return true;
        }
        return false;
    }

    /// 消息分段总开关（dice/reply_segment_enabled，默认开）。
    bool replySegmentEnabled() const {
        return cfg_.get<bool>("dice/reply_segment_enabled", true);
    }

    /// 显式 FormFeed 始终分页；长消息自动分段仍遵守开关与平台豁免。
    std::vector<std::string> segmentReply(const std::string& text,
                                          const std::string& platform = {}) const {
        if (text.find('\f') != std::string::npos) {
            std::vector<std::string> segments;
            for (const auto& page : message_break::split(text)) {
                auto parts = segmentReply(page, platform);
                segments.insert(segments.end(), parts.begin(), parts.end());
            }
            return segments;
        }
        if (!replySegmentEnabled()) return {text};
        if (platform == "qq_official" || platform == "discord" || platform == "kook")
            return {text};
        int maxW = cfg_.get<int>("dice/reply_segment_len", 600);
        if (maxW < 100) maxW = 100; if (maxW > 1000) maxW = 1000;
        auto cpLen = [](unsigned char c) -> int {
            return c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1; };
        auto width = [&](const std::string& s) {
            int w = 0; for (size_t i = 0; i < s.size();) { unsigned char c = s[i]; w += (c < 0x80 ? 1 : 2); i += cpLen(c); } return w; };
        if (width(text) <= maxW) return {text};
        std::vector<std::string> segs;
        std::string cur; int curW = 0;
        auto flush = [&] { if (!cur.empty()) { segs.push_back(cur); cur.clear(); curW = 0; } };
        size_t i = 0;
        while (i < text.size()) {
            size_t nl = text.find('\n', i);
            std::string line = text.substr(i, (nl == std::string::npos ? text.size() : nl) - i);
            i = (nl == std::string::npos ? text.size() : nl + 1);
            int lw = width(line);
            if (lw > maxW) {                 // 单行超长 → 软切：尽量在句读符号后断，别拦腰截断句子
                flush();
                size_t j = 0;
                while (j < line.size()) {
                    int cw = 0; size_t k = j, lastBreak = std::string::npos;
                    while (k < line.size()) {
                        unsigned char c = line[k]; int L = cpLen(c), w = (c < 0x80 ? 1 : 2);
                        if (cw + w > maxW) break;
                        cw += w; k += L;
                        if (isSoftBreak(line, k))           // k 处(即刚消费完的字符之后)是个好断点
                            lastBreak = k;
                    }
                    // 选断点：优先句读断点（且不能太靠前，避免碎片）；否则到 maxW 硬切。
                    size_t cut = k;
                    if (lastBreak != std::string::npos && lastBreak > j && (int)(width(line.substr(j, lastBreak - j))) >= maxW / 2)
                        cut = lastBreak;
                    if (cut <= j) cut = (k > j ? k : line.size());
                    std::string chunk = line.substr(j, cut - j);
                    j = cut;
                    if (j < line.size()) segs.push_back(chunk);   // 还有后续 → push；最后一块留给 cur
                    else { cur = chunk; curW = width(chunk); }
                }
                continue;
            }
            if (curW + lw > maxW && !cur.empty()) flush();
            if (!cur.empty()) cur += "\n";
            cur += line; curW += lw;
        }
        flush();
        return segs.empty() ? std::vector<std::string>{text} : segs;
    }

    /// 回复是否「引用」触发消息（默认 true=引用投掷对象的发言）。骰主可关
    /// （dice.quote_reply=false → 回复作为普通消息发出，不引用）。
    bool quoteReplyEnabled() const { return cfg_.get<bool>("dice/quote_reply", true); }

    // ─── 合并转发 (聊天记录形式) #6 ──────────────────────────
    // 开启后：多结果指令（.coc N / .dnd N）按「每条结果一个气泡」、过长会切多段的
    // 帮助文档等以合并转发发送。开关：dice.forward_long（默认关）。
    bool forwardEnabled() const { return cfg_.get<bool>("dice/forward_long", false); }
    // 字符数阈值（默认 1200）：任意回复的字符数超过它就强制走合并转发。仅在开关开时生效。
    int forwardThreshold() const { int n = cfg_.get<int>("dice/forward_threshold", 1200); return n < 1 ? 1 : n; }
    // 统计文本的「字符数」（UTF-8 码点数，CJK 也算 1），用于和阈值比较。
    static int textCharCount(const std::string& s) {
        int n = 0;
        for (size_t i = 0; i < s.size(); ) {
            unsigned char c = s[i];
            i += (c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 1);
            ++n;
        }
        return n;
    }
    // 指定本次回复的合并转发节点（每个元素=一个聊天气泡）。空=不指定（main.cpp 会按
    // 分段结果决定是否转发）。consumed via takeForwardNodes()。
    void setForwardNodes(std::vector<std::string> nodes) { forwardNodes_ = std::move(nodes); }
    std::vector<std::string> takeForwardNodes() { auto v = std::move(forwardNodes_); forwardNodes_.clear(); return v; }

    // [[bar:HP|{hp}|{hpmax}]] reads the selected character's card. Maxima use the same cap as
    // the character sheet (explicit max, saved max, or the derived formula).
    std::string resolveBarAttributes(const Message& msg, const std::string& text) const {
        if (text.find("[[bar:") == std::string::npos || cards_.cardLocked(msg.senderId, cardScope(msg), "r")) return text;
        return presentation::resolveBarPlaceholders(text, [&](std::string_view raw) -> std::optional<int> {
            const std::string name(raw);
            std::string key = name;
            for (char& c : key)
                if (static_cast<unsigned char>(c) < 128)
                    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            auto maxOf = [&](const std::string& base) {
                for (const auto& alias : explicitMaxNamesFor(base)) {
                    std::string folded = alias;
                    for (char& c : folded)
                        if (static_cast<unsigned char>(c) < 128)
                            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (folded == key || alias == name) return true;
                }
                return false;
            };
            for (const char* base : {"\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc", "\xe7\x90\x86\xe6\x99\xba", "\xe9\xad\x94\xe6\xb3\x95\xe5\x80\xbc"})
                if (maxOf(base)) return attrMax(base, msg);
            const auto canon = CharacterCardStore::canonical(name);
            auto value = cards_.getAttr(msg.senderId, cardScope(msg), canon);
            if (!value) return std::nullopt;
            if (canon == "\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc")
                if (auto shield = cards_.getAttr(msg.senderId, cardScope(msg), "\xe4\xb8\xb4\xe6\x97\xb6\xe7\x94\x9f\xe5\x91\xbd\xe5\x80\xbc"))
                    return *value + *shield;
            return value;
        });
    }

    std::string finalizeReply(const Message& actor, const Message& subject, std::string text, ContentFormat format) const {
        text = applySelf(actor, std::move(text), format, &subject);
        if (text.find("[[bar:") != std::string::npos) return resolveBarAttributes(subject, text);
        return text;
    }

    std::string applySelf(const Message& msg, std::string text,
                          ContentFormat format = ContentFormat::kPlainText, const Message* subject = nullptr) const {
        const auto& player = subject ? *subject : msg;
        if (text.find('{') == std::string::npos) return text;
        std::string call = resolveSelfCall(msg), name = resolveSelfName(msg);
        auto rep = [&](const char* tok, const std::string& val) {
            const std::string safe = format == ContentFormat::kMarkdown ? markdown::escapeLiteral(val) : val;
            const std::string_view t = tok;
            for (size_t p = 0; (p = text.find(t, p)) != std::string::npos; p += safe.size())
                text.replace(p, t.size(), safe);
        };
        rep("{self}", call);
        rep("{strSelfCall}", call);
        rep("{strSelfName}", name);
        rep("{strSelfNick}", name);
        // Other global vars (only fill any that a handler/renderReply left behind).
        if (text.find("{name}") != std::string::npos) rep("{name}", displayName(player));
        rep("{user}", msg.senderId);
        if (!msg.targetId.empty()) rep("{group}", msg.targetId);
        bool hasCard = msg.extra.is_object() && msg.extra.contains("card")
                       && msg.extra["card"].is_string() && !msg.extra["card"].get_ref<const std::string&>().empty();
        if (subject && text.find("{nick}") != std::string::npos && player.senderId != msg.senderId)
            rep("{nick}", displayNameRaw(player));
        else if (!msg.senderName.empty() || hasCard)
            rep("{nick}", resolveNickDisplay(msg));
        rep("{qqnick}",  qqNickOf(msg));
        rep("{card}",    groupCardOf(msg));
        if (text.find("{pcname") != std::string::npos) {
            const auto cardName = pcNameOf(player);
            rep("{pcname}", cardName);
            rep("{pcnamew}", nickWrap(cardName));
        }
        rep("{qqnickw}", nickWrap(qqNickOf(msg)));
        rep("{cardw}",   nickWrap(groupCardOf(msg)));
        if (text.find("{date}") != std::string::npos || text.find("{time}") != std::string::npos) {
            const std::time_t tt = std::time(nullptr);
            rep("{date}", utils::formatTimeInTimezone(tt, "%Y-%m-%d"));
            rep("{time}", utils::formatTimeInTimezone(tt, "%H:%M:%S"));
        }
        return text;
    }

private:
    /// `.strSelfName <名>` / `.strSelfCall <自称>` (Master)，复刻原版 .str<key>:
    /// 无参数/show 查看、reset/NULL 重置、否则设定。{self} 即引用这些。
    std::optional<std::string> tryHandleSelfText(Locale loc, const Message& msg, const std::string& cmd) {
        std::string lc = toLower(cmd);
        std::string field, label;
        if (lc.rfind("strselfname", 0) == 0)      { field = "self_name"; label = "strSelfName"; }
        else if (lc.rfind("strselfcall", 0) == 0) { field = "self_call"; label = "strSelfCall"; }
        else return std::nullopt;
        if (!isMaster(msg)) return std::string("");   // master-only, silent for others
        const std::string cfgKey = "dice/" + field;
        std::string val = trim(cmd.substr(11));       // both "strSelfName"/"strSelfCall" are 11 chars
        if (val.empty() || toLower(val) == "show") {
            std::string cur = cfg_.get<std::string>(cfgKey, std::string());
            return i18n_.tr(loc, "self.show",
                {{"key", label}, {"val", cur.empty() ? i18n_.tr(loc, "self.unset") : cur}});
        }
        if (toLower(val) == "reset" || val == "NULL") {
            cfg_.set<std::string>(cfgKey, std::string()); cfg_.save();
            return i18n_.tr(loc, "self.reset", {{"key", label}});
        }
        cfg_.set<std::string>(cfgKey, val); cfg_.save();
        return i18n_.tr(loc, "self.set", {{"key", label}, {"val", val}});
    }

    // 变量三来源（乾净值，无包裹符号）：QQ昵称 / 群名片 / 人物卡名。
    std::string qqNickOf(const Message& msg) const {
        if (!msg.senderName.empty()) return msg.senderName;
        return msg.platform == "qq_official" ? std::string("用户") : msg.senderId;
    }
    std::string groupCardOf(const Message& msg) const {
        if (msg.extra.is_object()) {
            auto it = msg.extra.find("card");
            if (it != msg.extra.end() && it->is_string()) return it->get_ref<const std::string&>();
        }
        return "";
    }
    std::string pcNameOf(const Message& msg) const {
        return session_deck::memberLabel(rollCardName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg))));
    }
    // 包裹符号（dice/nick_prefix|suffix，默认 <>）；空值不加包裹避免留下孤零零的 <>。
    std::string nickWrap(const std::string& v) const {
        if (v.empty()) return v;
        return cfg_.get<std::string>("dice/nick_prefix", std::string("<")) + v
             + cfg_.get<std::string>("dice/nick_suffix", std::string(">"));
    }
    std::string rollCardName(const std::string& uid, const std::string& card) const {
        // Legacy idx_pc treats "角色卡" as an unnamed placeholder, not a name.
        // Imported default cards keep it in metadata even though their binding
        // key is empty; it must not hide .nn after import or after .pc untag.
        auto name = cards_.displayName(uid, card);
        if (name == "角色卡") name.clear();
        return name;
    }
    /// 原始显示名（非占位人物卡名 > .nn 昵称 > 群名片/QQ）。用于设名片、先攻名等「存储/比较」场景。
    std::string displayNameRaw(const Message& msg) const {
        return displayNameRaw(msg, cards_.boundCard(msg.senderId, cardScope(msg)));
    }
    std::string displayNameRaw(const Message& msg, const std::string& bound) const {
        if (auto name = rollCardName(msg.senderId, bound); !name.empty()) return session_deck::memberLabel(name);
        std::string nn = getUserSetting(msg, "nick");
        if (!nn.empty()) return session_deck::memberLabel(nn);
        return session_deck::memberLabel(resolveNickDisplay(msg));
    }
    /// {nick} 变量专用：群名片 > QQ昵称 > senderId（不含人物卡名）。
    std::string resolveNickDisplay(const Message& msg) const {
        // 群名片优先（仅群内有效）
        if (auto card = groupCardOf(msg); !card.empty()) return card;
        return qqNickOf(msg);
    }
    /// 回复中使用的显示名：用可配置前后缀包裹（默认 <>，如 <希亚>）。骰主可改
    /// dice.nick_prefix/nick_suffix（留空=不包裹）。设名片/先攻名等用 displayNameRaw。
    std::string displayName(const Message& msg) const {
        return nickWrap(displayNameRaw(msg));
    }

    // ─── .jrrp 今日人品 (deterministic per user per day) ──────

    std::optional<std::string> tryHandleJrrp(Locale loc, const Message& msg, const std::string& cmd) {
        // .jrrp 今日人品 / .mrrp 明日人品 / .zrrp 昨日人品。
        // 三者机制相同（hash(QQ+日期)），只是「确定性日期」不同：今天 / 明天 / 昨天。
        std::string lc = toLower(trim(cmd));
        auto [head, subRaw] = splitCommand(lc);
        const std::string sub = toLower(trim(subRaw));
        if (head == "jrrp" && (sub == "on" || sub == "off")) {
            if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "group.private");
            if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
            const bool enabled = sub == "on";
            setGroupCmdDisabled(msg, "jrrp", !enabled);
            return i18n_.tr(loc, enabled ? "gate.cmd_on" : "gate.cmd_off", {{"cmd", "jrrp"}});
        }
        if (!sub.empty()) return std::nullopt;
        const char* key; long dayOffset;
        if (head == "jrrp")      { dayOffset = 0;      key = "fun.jrrp"; }
        else if (head == "mrrp") { dayOffset = 86400;  key = "fun.mrrp"; }   // 明日
        else if (head == "zrrp") { dayOffset = -86400; key = "fun.zrrp"; }   // 昨日
        else return std::nullopt;
        const char* fmt = "%Y%m%d";

        const std::time_t t = std::time(nullptr) + dayOffset;
        const std::string buf = utils::formatTimeInTimezone(t, fmt);
        size_t h = std::hash<std::string>{}(msg.senderId + std::string(buf));
        int val = static_cast<int>(h % 100) + 1;   // 1..100
        return i18n_.tr(loc, key, {{"nick", displayName(msg)}, {"res", std::to_string(val)}});
    }

    // ─── .ti / .li 疯狂症状 (COC7 madness tables) ────────────

    std::optional<std::string> tryHandleInsane(Locale loc, const Message& msg, const std::string& cmd) {
        std::string lc = toLower(cmd);
        bool temp;
        const std::string word = splitCommand(lc).first;   // 与原版一样不理会后面的文字
        if (word == "ti") temp = true;
        else if (word == "li") temp = false;
        else return std::nullopt;
        if (coc7rRule(msg, "sanity")) return temp ? coc7rStatus(loc,msg,coc7r::sanityState(coc7rState(msg)))
            : coc7rText(loc,"changed_help");

        int sym = engine_.roll("1d10").modifiedTotal;   // 1..10
        int dur = engine_.roll("1d10").modifiedTotal;
        std::string symText = temp ? TempInsanity[sym] : LongInsanity[sym];
        std::string res = "1D10=" + std::to_string(sym) + "\n\xe7\x97\x87\xe7\x8a\xb6: " + symText; // 症状:

        I18n::Args a;
        a["pc"] = displayName(msg);
        a["nick"] = displayName(msg);
        a["dur"] = "1D10=" + std::to_string(dur);
        if (sym == 9) {
            int d = engine_.roll("1d100").modifiedTotal;
            a["detail_roll"] = "1D100=" + std::to_string(d);
            a["detail"] = strFear[d];
        } else if (sym == 10) {
            int d = engine_.roll("1d100").modifiedTotal;
            a["detail_roll"] = "1D100=" + std::to_string(d);
            a["detail"] = strPanic[d];
        }
        res = I18n::interpolate(res, a);
        return i18n_.tr(loc, temp ? "card.insane.temp" : "card.insane.long",
            {{"nick", displayName(msg)}, {"res", res}});
    }

    // ─── .name / .gn 随机名 ──────────────────────────────────

    std::string pickFrom(const std::vector<std::string>& v) {
        if (v.empty()) return "";
        int i = engine_.roll("1d" + std::to_string(v.size())).modifiedTotal - 1;
        if (i < 0 || i >= (int)v.size()) i = 0;
        return v[i];
    }
    // 原版 DiceEvent.cpp:2565：有「随机姓名_类型」就抽它，否则抽混合的「随机姓名」。
    // 牌堆可由骰主覆盖或新增，因此不限定类型名单。
    std::string nameDeck(std::string type) const {
        type = toLower(type);
        if (type == "zh") type = "cn";
        const std::string deck = "随机姓名_" + type;
        return !type.empty() && deck_.has(deck) ? deck : "随机姓名";
    }
    std::string drawName(const std::string& deck) {
        return trim(deck_.drawFromDeck(deck).value_or(""));
    }
    std::optional<std::string> tryHandleName(Locale loc, const Message& msg, const std::string& cmd) {
        std::string lc = toLower(cmd);
        std::string rest;
        if (lc.rfind("name", 0) == 0) rest = trim(cmd.substr(4));
        else if (lc.rfind("gn", 0) == 0) rest = trim(cmd.substr(2));
        else return std::nullopt;

        std::string deck = nameDeck(""), gender;
        int n = 1;
        std::istringstream iss(rest);
        std::string tok;
        while (iss >> tok) {
            // 类型与数量可以连写（.name en3），与原版一致。
            const auto digits = std::min(tok.find_first_of("0123456789"), tok.size());
            if (const auto word = toLower(tok.substr(0, digits)); word == "男" || word == "男性" || word == "m" || word == "male") gender = "_男";
            else if (word == "女" || word == "女性" || word == "f" || word == "female") gender = "_女";
            if (digits) if (const auto named = nameDeck(tok.substr(0, digits)); named != nameDeck("")) deck = named;
            if (digits < tok.size() && isAllDigits(tok.substr(digits))) n = parseIntOr(tok.substr(digits), 1);
        }
        if (n < 1) n = 1;
        if (n > 10) return i18n_.tr(loc, "fun.name.too_many");
        if (deck_.has(deck + gender)) deck += gender;
        std::string res;
        for (int i = 0; i < n; ++i) {
            if (i) res += "  ";
            res += drawName(deck);
        }
        return i18n_.tr(loc, "fun.name.result", {{"nick", displayName(msg)}, {"res", res}});
    }

    // ─── .en 技能成长 ────────────────────────────────────────

    std::optional<std::string> tryHandleEn(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("en", 0) != 0) return std::nullopt;
        if (!groupFeatureEnabled(msg, "roll")) return std::string();
        std::string rest = trim(cmd.substr(2));      // 支持 ".en 侦查" 与 ".en侦查"
        // `.en`：成长所有检定成功过的技能；`.en list` / `.en clr` 查看与清空。
        if (const auto sub = toLower(rest); sub.empty() || sub == "list" || sub == "clr") {
            const auto skills = growthList(msg);
            if (skills.empty()) return i18n_.tr(loc, sub.empty() ? "card.en.usage" : "card.en.marks_empty");
            if (sub == "list") return i18n_.tr(loc, "card.en.marks", {{"nick", displayName(msg)}, {"list", joinNames(skills)}});
            if (sub == "clr") { saveGrowthList(msg, {}); return i18n_.tr(loc, "card.en.marks_cleared", {{"nick", displayName(msg)}}); }
            std::string out;
            for (const auto& skill : skills) out += (out.empty() ? "" : "\n") + runEnOne(loc, msg, skill);
            return out;
        }
        // `.en(5) 侦查`：指定出目，多项技能共用。
        std::optional<int> fixed;
        if (auto parsed = parseCheckRollOverride(rest); parsed.present && parsed.valid && isAllDigits(parsed.expression)) {
            fixed = parseIntOr(parsed.expression, 0);
            if (*fixed < 1 || *fixed > 100) return i18n_.tr(loc, "dice.check.preview_range");
            rest = trim(parsed.rest);
            if (rest.empty()) return i18n_.tr(loc, "card.en.usage");
        }

        // 批量：'|' 分隔；或多个「纯技能名」以空格分隔（海豹 .en 侦查 聆听）。
        std::vector<std::string> specs;
        if (rest.find('|') != std::string::npos) {
            size_t p = 0;
            while (p <= rest.size()) {
                size_t c = rest.find('|', p);
                std::string s = trim(rest.substr(p, c == std::string::npos ? std::string::npos : c - p));
                if (!s.empty()) specs.push_back(s);
                if (c == std::string::npos) break;
                p = c + 1;
            }
        } else {
            std::vector<std::string> toks;
            { std::istringstream iss(rest); std::string t; while (iss >> t) toks.push_back(t); }
            bool allNames = toks.size() >= 2;
            for (auto& t : toks)
                if (t.find_first_of("0123456789+-/") != std::string::npos) { allNames = false; break; }
            if (allNames) specs = toks;           // 批量技能
            else specs.push_back(rest);           // 单条（可带技能值 / 成长值）
        }

        std::string out;
        for (auto& s : specs) { if (!out.empty()) out += "\n"; out += runEnOne(loc, msg, s, fixed); }
        return out;
    }

    // 单条成长检定：.en 技能 [技能值] [([失败成长]/)成功成长]；成长值以 +/- 开头。
    std::string runEnOne(Locale loc, const Message& msg, const std::string& spec, std::optional<int> fixed = {}) {
        const auto parsed = legacy_args::growth(spec);
        if (!parsed.valid) return i18n_.tr(loc, "card.en.usage");
        const auto attr = parsed.attr.empty() ? i18n_.tr(loc, "card.en.default_name") : profileAttribute(msg, parsed.attr);
        const bool sanityRules = coc7rRule(msg, "sanity");
        if (sanityRules && cards_.cardLocked(msg.senderId, cardScope(msg), "w")) return i18n_.tr(loc, "card.locked_w");
        if (sanityRules && CharacterCardStore::canonical(attr) == "幸运" && coc7r::sanityState(coc7rState(msg)).changed)
            return coc7rText(loc, "changed_luck");
        // Sanity Revisited p.94: reaching 90 restores 2D6 SAN, saved with the skill.
        const auto profileCard = sanityRules ? cards_.snapshot(msg.senderId,cards_.boundCard(msg.senderId,cardScope(msg)))
            : std::optional<CharacterCardStore::Snapshot>{};
        int skill;
        if (parsed.value) skill = *parsed.value;
        else {
            auto value = checkAttribute(msg, attr);
            if (!value) return i18n_.tr(loc, "dice.check.no_card", {{"attr", attr}});
            skill = *value;
        }
        unmarkGrowth(msg, attr);
        auto check = engine_.roll(fixed ? std::to_string(*fixed) : "1d100");
        if (!check.ok()) return i18n_.tr(loc, "dice.error.roll", {{"error", check.error}});
        const int r = check.modifiedTotal;
        const bool success = r > skill || r > 95;
        const auto nick = displayName(msg);
        const std::string res = "1D100=" + std::to_string(r) + "/" + std::to_string(skill);
        auto args = outcomeArgs(nick, attr, "", check.formattedOutput, r, skill,
            i18n_.trFragment(loc, success ? "dice.level.regular" : "dice.level.failure"));
        args["res"] = res;
        args["change"] = "";
        args["final"] = std::to_string(skill);
        auto expression = success ? parsed.success : parsed.failure;
        if (success && coc7rRule(msg, "take5") && coc7r::isSkill(attr) && !parsed.explicitGrowth) expression = "+5";
        auto renderGrowth = [&](const std::string& nativeKey, const std::string& compatibilityKey) {
            if (auto reply = outcomeCandidates(loc, "growth", success ? "regular" : "failure", args,
                    args["change"].empty() ? "unchanged" : "")) return *reply;
            if (!i18n_.hasConfigured(loc, nativeKey) && (i18n_.hasConfigured(loc, "dice.compat.growth.base") ||
                i18n_.hasConfigured(loc, compatibilityKey))) {
                auto legacyArgs = args; legacyArgs["res"] += " " + I18n::fragmentPlainText(args, "level");
                return i18n_.tr(loc, compatibilityKey, legacyArgs);
            }
            return i18n_.tr(loc, nativeKey, args);
        };
        if (expression.empty()) return renderGrowth("card.en.fail", "dice.compat.growth.unchanged");
        // Each side keeps its own sign: -1/+1 means lose on failure, gain on success.
        const auto growth = rollFor(msg,
            expression.front() == '+' || expression.front() == '-' ? "0" + expression : expression);
        if (!growth.ok()) return rollError(loc, growth.error);
        const int64_t final = static_cast<int64_t>(skill) + growth.modifiedTotal;
        if (final < (std::numeric_limits<int>::min)() || final > (std::numeric_limits<int>::max)())
            return i18n_.tr(loc, "card.en.usage");
        std::string masteryNote;
        if (profileCard) {
            std::map<std::string,int> changed{{attr,static_cast<int>(final)}};
            const auto previous=cards_.getAttr(msg.senderId,cardScope(msg),attr);
            const auto san=cards_.getAttr(msg.senderId,cardScope(msg),"理智");
            if (coc7r::isSkill(attr) && previous && *previous<90 && final>=90 && san && *san>0 && *san<=99) {
                const auto gain=engine_.roll("2d6");
                if (!gain.ok()) return i18n_.tr(loc,"dice.error.roll",{{"error",gain.error}});
                const int next=(std::max)(*san,(std::min)(*san+gain.modifiedTotal,coc7rAttr(msg,"最大理智").value_or(99)));
                changed["理智"]=next;
                masteryNote="\n"+coc7rText(loc,"mastery",{{"gain",std::to_string(next-*san)},{"san",std::to_string(next)}});
            }
            if (!coc7rSave(msg,*profileCard,coc7r::sanityState(coc7rStateFrom(msg,profileCard->data)),changed))
                return coc7rText(loc,"conflict");
        } else cards_.setAttr(msg.senderId, cardScope(msg), attr, static_cast<int>(final));
        args["change"] = growth.detail.empty() ? expression + "=" + std::to_string(growth.modifiedTotal) : growth.detail;
        args["final"] = std::to_string(final);
        return renderGrowth(success ? "card.en.success" : "card.en.fail_grow",
            success ? "dice.compat.growth.success" : "dice.compat.growth.failure") + masteryNote;
    }

    // ─── .nn 改名 ────────────────────────────────────────────

    std::optional<std::string> tryHandleNN(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("nn", 0) != 0) return std::nullopt;
        std::string name = trim(cmd.substr(2));
        std::string oldName = displayNameRaw(msg);   // 旧名用原始名，避免「<A>」双重包裹（新名 name 本就是原始输入）
        // A nonempty binding identifies a named card, which .nn also renames.
        // The default card's key is empty; do not rewrite its global metadata
        // to set a local nickname. displayNameRaw ignores its legacy placeholder.
        std::string bound = cards_.boundCard(msg.senderId, cardScope(msg));
        if (name.empty() || toLower(name) == "del") {
            clearUserSetting(msg, "nick");
            return i18n_.tr(loc, "fun.nn.clear", {{"old", oldName}});
        }
        if (toLower(name) == "clr") {
            clearAllNicknames(msg.senderId);
            return i18n_.tr(loc, "fun.nn.clear_all", {{"nick", displayName(msg)}});
        }
        if (name.size() > 50) return i18n_.tr(loc, "fun.nn.too_long");
        if (!bound.empty() && bound != name) cards_.renameCard(msg.senderId, bound, name);
        setUserSetting(msg, "nick", name);
        return i18n_.tr(loc, "fun.nn.set", {{"old", oldName}, {"new", name}});
    }

    // ─── .set 默认骰 ─────────────────────────────────────────

    std::optional<std::string> tryHandleSet(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd).rfind("set", 0) != 0) return std::nullopt;
        std::string rest = trim(cmd.substr(3));
        const std::string nick = displayName(msg);
        if (rest.empty()) {
            clearUserSetting(msg, "defaultDice");
            return i18n_.tr(loc, "fun.set.reset", {{"nick", nick}, {"default", "100"}});
        }
        // .set list/show → 列出可用规则系统 + 标记本群当前激活的（规则包深化）。
        if (std::string rl = toLower(rest); rl == "list" || rl == "show" || rl == "?") {
            std::string active = getGroupSetting(msg, "ruleSystem");
            std::string list; std::set<std::string> shownKeys;
            { std::shared_lock<std::shared_mutex> lk(rulesLock());
              for (auto& rp : rulePacks()) {
                  if (!rp.enabled || rp.setKeys.empty()) continue;
                  shownKeys.insert(toLower(rp.setKeys[0]));
                  if (!list.empty()) list += "\n";
                  bool act = (rp.name == active) || (toLower(rp.setKeys[0]) == toLower(active));
                  list += std::string(act ? "\xe2\x98\x85 " : "\xe3\x80\x80")   // ★ / 全角空格对齐
                        + rp.setKeys[0] + " — " + rp.fullName;
              }
              for (auto& b : rulePackBundles()) {   // 纯插件包（无 JSON 规则）声明的 setKey
                  if (!b.enabled || b.setKeys.empty() || shownKeys.count(toLower(b.setKeys[0]))) continue;
                  if (!list.empty()) list += "\n";
                  bool act = (toLower(b.setKeys[0]) == toLower(active));
                  list += std::string(act ? "\xe2\x98\x85 " : "\xe3\x80\x80") + b.setKeys[0] + " — " + b.name;
              } }
            if (!shownKeys.count("dnd5e") && !shownKeys.count("dnd"))
                list += (list.empty() ? "" : "\n") + std::string(dndModeOn(msg) ? "★ " : "　") + "dnd5e — Dungeons & Dragons 5e";
            if (list.empty()) list = i18n_.tr(loc, "fun.set.list_empty", {});
            return i18n_.tr(loc, "fun.set.list", {{"list", list},
                {"active", active.empty() ? i18n_.tr(loc, "fun.set.none", {}) : active}});
        }
        // .set <规则包key>（coc7/dnd/5e…）→ 切换本群规则系统 + 默认骰面数。仅群管可改。
        if (auto rp = rulePackByKey(rest)) {
            if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "fun.set.group_only");
            if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "fun.set.no_perm");
            setGroupSetting(msg, "ruleSystem", rp->name);
            const bool dnd = dndSystem(rp->name) || std::any_of(rp->setKeys.begin(), rp->setKeys.end(),
                [](const auto& key) { return dndSystem(key); });
            setGroupSetting(msg, "dndMode", dnd ? "1" : "0");
            if (rp->diceSides > 0) setGroupSetting(msg, "groupDefaultDice", std::to_string(rp->diceSides));
            return i18n_.tr(loc, "fun.set.rule",
                {{"nick", nick}, {"name", rp->fullName}, {"sides", std::to_string(rp->diceSides)}});
        }
        // 规则包深化：包(bundle)在 pack.json 声明的 setKey（规则逻辑由包内 lua/js 插件实现，无 JSON 规则）
        // → 也可激活（ruleSystem 存该 setKey，使包内插件按群 gating 生效）。
        {
            std::string rl = toLower(rest); std::string bname, bkey;
            { std::shared_lock<std::shared_mutex> lk(rulesLock());
              for (auto& b : rulePackBundles()) {
                  if (!b.enabled) continue;
                  for (auto& k : b.setKeys) if (toLower(k) == rl) { bname = b.name; bkey = b.setKeys[0]; break; }
                  if (!bname.empty()) break;
              } }
            if (!bname.empty()) {
                if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "fun.set.group_only");
                if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "fun.set.no_perm");
                setGroupSetting(msg, "ruleSystem", bkey);
                setGroupSetting(msg, "dndMode", dndSystem(bkey) ? "1" : "0");
                return i18n_.tr(loc, "fun.set.rule", {{"nick", nick}, {"name", bname}, {"sides", "100"}});
            }
        }
        if (const bool dnd = dndSystem(rest); dnd || toLower(rest) == "coc") {   // 没有同名规则包时使用内置模式
            if (!dnd) return tryHandleSet(loc, msg, "set coc7");
            if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "fun.set.group_only");
            if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "fun.set.no_perm");
            selectDndMode(msg, true);
            return i18n_.tr(loc, "setdnd.on");
        }
        if (!isAllDigits(rest)) return i18n_.tr(loc, "fun.set.usage");
        int n = parseIntOr(rest, 100);
        if (n < 1 || n > 9999) return i18n_.tr(loc, "fun.set.invalid");
        setUserSetting(msg, "defaultDice", std::to_string(n));
        return i18n_.tr(loc, "fun.set.done", {{"nick", nick}, {"default", std::to_string(n)}});
    }

    // ─── .sleep 休息 ─────────────────────────────────────────

    std::optional<std::string> tryHandleSleep(Locale loc, const Message& msg, const std::string& cmd) {
        if (toLower(cmd) != "sleep") return std::nullopt;
        return i18n_.tr(loc, "fun.sleep", {{"nick", displayName(msg)}});
    }

    // ─── State ───────────────────────────────────────────────

    LiveLogService* liveLogs_ = nullptr;
    Database& db_;
    feedback::Center feedback_;
    ConfigManager& cfg_;
    DiceEngine& engine_;
    I18n& i18n_;
    LocaleResolver& resolver_;
    CharacterCardStore& cards_;
    CardDeck& deck_;
    AdapterManager& adapters_;
    std::atomic<bool> updateWatching_{false};   // 同一时间只跟踪一个 .system update
    cloud_cards::Service cloudCards_;
    identity_email::Service identityEmail_;
    struct IdentityBindPending {
        std::string qq;
        bool oauth;
        std::chrono::steady_clock::time_point expires;
    };
    std::mutex identityBindMutex_;
    std::unordered_map<std::string, IdentityBindPending> identityBindPending_;
    censor::Matcher sensitiveWordMatcher_;
    PersonaManager* personaMgr_ = nullptr;  // set via setPersonaManager()
    ReplyManager* replyManager_ = nullptr;
    LuaTaskExistsFn luaTaskExists_;
    LuaTaskRunFn luaTaskRun_;
    ScheduledPluginCommandFn scheduledPluginCommand_;
    // 卡片模板（原版 CardTemp）：JS 求值钩子（main.cpp 注入 jsMod.evalString）+ preset 注册表缓存。
    std::function<std::optional<std::string>(const std::string&)> jsEval_;
    mutable std::map<std::string, std::vector<CardPresetItem>> cardPresets_;
    mutable bool cardPresetsLoaded_ = false;

    // When set during handleMessage, the message loop quotes THIS message id in
    // the reply instead of the triggering message (e.g. .log on quotes the prior
    // .log off). Consumed (and cleared) via takeQuoteOverride() after each call.
    std::string quoteOverride_;

    // #6：本次回复要以合并转发发送的节点（每元素=一个气泡）。由 .coc/.dnd 等多结果
    // 指令在 forwardEnabled() 时填充；main.cpp 取走后以 send_group_forward_msg 发出。
    std::vector<std::string> forwardNodes_;

    // 插件帮助提供器（main.cpp 注入），供 .help 合并插件 cmd.help。
    HelpProviderFn helpProvider_;
    HelpProviderFn legacyModHelpProvider_;
    LegacyHelpRenderFn legacyModHelpRenderer_;
    TemplateDirectoryFn templateDirectory_;
    LegacyMessageStageFn legacyMessageStage_;
    LegacyLogEndFn legacyLogEndHook_;
    LegacyEventHookFn legacyEventHook_;
    ScopedHelpFn legacyRuleHelp_;
    PluginListFn pluginProvider_;   // 
    PluginCommandClaimFn pluginCommandClaim_;
    ModListFn modProvider_;
    ModActionFn modAction_;

    // .rules 规则速查的懒加载缓存（rules/*.json）。mutable：在 const 查询里填充。
    mutable bool rulesLoaded_ = false;
    mutable std::map<std::string, std::map<std::string, std::string>> ruleBooks_;  // book → (entry → desc)
    mutable std::map<std::string, std::string> ruleAlias_;                          // alias → book
};

} // namespace dice
