#pragma once
#include "../common/log_reply.h"
#include <cstdlib>
#include "ai_settings_patch.h"
#include "../common/weighted_templates.h"
#include "../common/template_markdown.h"
#include "../common/check_reply.h"
#include "../common/template_preview.h"
// ─── Dice!Next v3.0.0 — Real API Service ─────────────────────
// Direct Drogon handler implementations backed by Database + ConfigManager.
// Provides full CRUD for adapters, replies, dice rules, and system status.

#include "../storage/database.h"
#include "../common/libcurl_http.h"
#include "network_info_service.h"
#include "storage_service.h"
#include "../storage/group_account_settings.h"
#include "../config/config_manager.h"
#include "../config/scoped_settings.h"
#include "../core/dice/dice_engine.h"
#include "../core/dice/dice_expression.h"
#include "../common/utils.h"
#include "../common/markdown.h"
#include "../common/reply_preview.h"
#include "../common/version.h"
#include "../common/bot_message.h"
#include "../adapter/adapter_interface.h"
#include "../adapter/adapter_manager.h"
#include "../adapter/onebot_v11_adapter.h"
#include "../adapter/milky_adapter.h"
#include "../adapter/qq_official_adapter.h"
#include "../adapter/discord_adapter.h"
#include "../adapter/kook_adapter.h"
#include "../adapter/openopq_adapter.h"
#include "../core/deck/card_deck.h"
#include "../core/deck/deck_file_utils.h"
#include "../core/reply/reply_manager.h"
#include "../core/mod/js_plugin_manager.h"
#include "../core/mod/lua_plugin_manager.h"
#include "../core/command_router.h"
#include "../core/help_catalog.h"
#include "../core/identity/identity_binding.h"
#include "../platform/system_info.h"
#include "sysinfo_json.h"
#include "diagnostics_bundle.h"
#include "statistics_range.h"
#include "dashboard_log_stream.h"
#include "../i18n/i18n.h"
#include "../common/types.h"
#include "group_chat_buffer.h"
#include "chat_history.h"
#include "chat_recent.h"
#include "group_management.h"
#include "group_list.h"
#include "broadcast_manager.h"
#include "log_service.h"
#include "log_usage.h"
#include "log_preview.h"
#include "game_session_list.h"
#include "ai_gateway.h"     // AI 网关
#include "ai_usage.h"       // AI 用途分配
#include "knowledge_search.h" // AI 知识库
#include "ai_polish.h"      // 润色（默认提示词）
#include "ai_translate.h"   // 翻译（默认提示词）
#include "ai_chat.h"        // 智能化阶段A：对话（默认提示词）
#include "ai_memory.h"      // 智能化阶段B：记忆（摘要默认提示词）
#include "ai_npc.h"         // 智能化阶段E：NPC 扮演
#include "chat_persistence.h"
#include "ai_vision.h"      // 多模态图像识别（默认提示词）
#include "ai_vision_config.h"
#include "notice_manager.h" // B：通知系统（全局开关变更推送）
#include "notice_api.h"
#include "notice_http.h"
#include "heart_service.h"  // 心跳上报（heart.dice.zone）
#include "cloudban_service.h" // 云黑名单同步（cloudban.dice.zone）
#include "backup_service.h"
#include "update_service.h"
#include "../storage/legacy_import_v2.h"
#include "../storage/seal_import.h"
#include "plugin_verify.h"
#include "../core/causal/causal_rule_manager.h"
#include "../core/causal/cooldown_manager.h"
#include "../core/causal/counter_store.h"
#include "../core/persona/persona_manager.h"
#include "../core/reply/reply_definition.h"
#include "../core/reply/poke_reply.h"

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>
#include <drogon/utils/Utilities.h>   // base64Encode（网页带图导出内嵌图片）
#include <nlohmann/json.hpp>
#include <sstream>
#include <fstream>
#include <filesystem>
#include <map>
#include <set>
#include <unordered_set>
#include <unordered_map>
#include <algorithm>
#include <array>
#include <tuple>
#include <cmath>
#include <ctime>
#include <thread>
#include <chrono>
#include <cstdint>

namespace dice::api {

// 路径 → UTF-8 窄串（Windows .string() 走 ANSI，特殊字符文件名会抛；u8string 永不抛）。
static inline std::string dnx_u8str(const std::filesystem::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

using J = nlohmann::json;

inline J outcomeTextMetadata(const I18n& i18n, Locale loc, const std::string& key) {
    const auto* family = check_reply::familyForKey(key);
    const bool compatibility = legacy_check_replies::isKey(key);
    std::vector<std::string> references;
    bool mapped = false;
    for (const auto& [original, target] : legacyv2::msgKeyMap()) {
        references.push_back(original);
        mapped = mapped || target == key;
    }
    if (const auto* session = log_reply::find(key)) {
        J vars = J::array();
        auto add = [&](const std::string& name, const std::string& description) {
            vars.push_back({{"name", name}, {"desc", i18n.tr(loc, "tplvar." + description)}, {"optional", true}});
        };
        add("log_name", "log_name");
        add("log_id", "log_id");
        add("game.log_name", "log_title_alias");
        add("count", "log_count");
        add("name", session->legacyName ? "log_title_alias" : "log_player");
        add("nick", "log_operator");
        if (session->legacyId) add("id", "log_id");
        if (key == "log.paused_status") add("date", "log_date");
        J metadata{{"vars", vars}};
        if (mapped) metadata["legacyReferences"] = references;
        return metadata;
    }
    if (!family && !compatibility) return mapped ? J{{"legacyReferences", references}} : J::object();
    J vars = J::array();
    for (const auto& name : compatibility ? legacy_check_replies::variables(key) : check_reply::variables(key)) {
        const std::string descKey = "tplvar." + name;
        const std::string desc = i18n.tr(loc, descKey);
        vars.push_back(J{{"name", name}, {"desc", desc == descKey ? "" : desc}});
    }
    J metadata{{"vars", vars}, {"legacyReferences", references}};
    if (compatibility) metadata["legacyCompatibility"] = true;
    else { metadata["outcome"] = {{"family", family->name}, {"grade", check_reply::gradeForKey(key)}};
        metadata["fallbackKeys"] = check_reply::fallbackKeys(key);
        const auto detail = check_reply::representativeDetailKey(family->name, check_reply::gradeForKey(key));
        if (!detail.empty()) metadata["inheritedDetailKey"] = detail; }
    return metadata;
}
using CB = std::function<void(const drogon::HttpResponsePtr&)>;
using Req = const drogon::HttpRequestPtr&;

static J ok(const J& d = nullptr) { return J{{"code",0},{"message","ok"},{"data",d}}; }
static J fail(const std::string& msg, int c = 1) { return J{{"code",c},{"message",msg},{"data",nullptr}}; }
static void jsonReply(const J& j, CB&& cb) {
    auto r = drogon::HttpResponse::newHttpResponse();
    r->setContentTypeCode(drogon::CT_APPLICATION_JSON);
    // error_handler::replace：遇到非法 UTF-8 字节用 U+FFFD 替换而非抛异常，
    // 避免单条脏数据（如旧库里编码异常的备注）导致整个接口 500。
    r->setBody(j.dump(-1, ' ', false, J::error_handler_t::replace));
    cb(r);
}

static MatchType matchTypeFromStr(const std::string& mt) {
    return matchTypeFromString(mt);
}

// Build a ReplyRule from the API JSON. Accepts the enhanced shape
// (conditions[]/logic/results[]) and falls back to the legacy single fields.
static ReplyRule replyRuleFromJson(const J& j) {
    ReplyRule rule;
    rule.channelScope = j.value("channelScope", std::string("global"));
    rule.channelTarget = j.value("channelTarget", std::string());
    rule.priority = j.value("priority", 100);
    rule.enabled  = j.value("enabled", true);
    rule.logic    = j.value("logic", std::string("or")) == "and" ? "and" : "or";
    if (j.contains("conditions") && j["conditions"].is_array() && !j["conditions"].empty()) {
        for (auto& c : j["conditions"]) {
            std::string content = c.value("content", std::string());
            if (content.empty()) continue;
            rule.conditions.push_back({matchTypeFromStr(c.value("type", std::string("keyword"))), content});
        }
    }
    if (rule.conditions.empty())
        rule.conditions.push_back({matchTypeFromStr(j.value("matchType", std::string("keyword"))),
                                   j.value("matchContent", std::string())});
    reply_definition::readResults(j, rule);
    rule.legacyReferences = j.value("legacyReferences", false);
    rule.sealTemplate = j.value("sealTemplate", false);
    rule.matchType = rule.conditions[0].type;
    rule.matchContent = rule.conditions[0].content;
    // 触发限制（原版 DiceTriggerLimit 常用子集）。
    rule.prob        = (std::clamp)(j.value("prob", 100), 0, 100);
    rule.cooldownSec = (std::max)(0, j.value("cooldownSec", 0));
    rule.scopeMode   = j.value("scopeMode", std::string());
    if (rule.scopeMode != "allow" && rule.scopeMode != "deny") rule.scopeMode.clear();
    rule.scopeIds    = j.value("scopeIds", std::string());
    rule.cooldownNotice = j.value("cooldownNotice", std::string());
    rule.dayLimit       = (std::max)(0, j.value("dayLimit", 0));
    rule.dayLimitNotice = j.value("dayLimitNotice", std::string());
    rule.scopeUsersMode = j.value("scopeUsersMode", std::string());
    if (rule.scopeUsersMode != "allow" && rule.scopeUsersMode != "deny") rule.scopeUsersMode.clear();
    rule.scopeUsers     = j.value("scopeUsers", std::string());
    return rule;
}

// 保存前校验规则（返回空串=通过）。正则写错以前会静默存库，变成永不命中的死规则。
static std::string replyRuleValidate(const ReplyRule& rule) {
    if (auto error = reply_channel_scope::validate(rule.channelScope, rule.channelTarget); !error.empty()) return error;
    if (auto error = reply_definition::validateWeights(rule); !error.empty()) return error;
    for (const auto& c : rule.conditions) {
        if (c.type == MatchType::kRegex) {
            std::string err;
            if (!ReplyMatcher::validateRegex(c.content, &err))
                return "invalid regex '" + c.content + "': " + err;
        }
        if (c.type == MatchType::kLength && !ReplyMatcher::lengthRange(c.content)) return "字数条件无效：" + c.content;
    }
    bool hasResult = false;
    for (const auto& r : rule.results) if (!r.empty()) { hasResult = true; break; }
    if (!hasResult) return "reply content required";
    if (rule.conditions.empty() || rule.conditions[0].content.empty()) return "match content required";
    return {};
}

static std::string requireOfficialReceiveMode(const J& source) {
    const char* key = source.contains("qqReceiveMode") ? "qqReceiveMode"
        : source.contains("receiveMode") ? "receiveMode" : nullptr;
    if (!key) return "gateway";
    if (!source[key].is_string()) throw std::runtime_error("接收方式只能是 gateway 或 webhook");
    const auto mode = source[key].get<std::string>();
    if (mode != "gateway" && mode != "webhook") throw std::runtime_error("接收方式只能是 gateway 或 webhook");
    return mode;
}

static std::string storedReceiveMode(const J& cfg) {
    return qqwebhook::isWebhook(cfg.value("receiveMode", std::string())) ? "webhook" : "gateway";
}

template <typename Storage>
static void audienceCounts(Storage* st, int& players, int& groups) {
    players = 0;
    groups = 0;
    if (!st) return;
    try { players = static_cast<int>(st->template count<PlayerProfileRow>()); } catch (...) {}
    try {
        // Match the group listing: account records override shared discovery data.
        std::set<std::string> live, sharedHidden, bound;
        std::map<std::string, std::pair<std::string, bool>> accounts;
        for (const auto& row : st->template get_all<GroupSettingRow>()) {
            if (row.groupId.empty()) continue;
            const auto id = row.platform + '\x1f' + row.groupId;
            live.insert(id);
            if ((row.key == "__removed" || row.key == "__recordExpired") && row.value == "1") sharedHidden.insert(id);
        }
        for (const auto& row : st->template get_all<GroupAccountSettingRow>()) {
            if (row.groupId.empty()) continue;
            const auto id = row.platform + '\x1f' + row.groupId;
            bound.insert(id);
            auto& item = accounts[row.adapterId + '\x1f' + id]; item.first = id;
            if ((row.key == "__removed" || row.key == "__recordExpired") && row.value == "1") item.second = true;
        }
        for (const auto& id : bound) live.erase(id);
        for (const auto& [_, item] : accounts) if (!item.second) live.insert(item.first);
        for (const auto& id : sharedHidden) live.erase(id);
        groups = static_cast<int>(live.size());
    } catch (...) {}
}

static J adapterToJson(const AdapterRow& a, const std::string& lastActive = std::string()) {
    J cfg = J::parse(a.config, nullptr, false);
    if (!cfg.is_object()) cfg = J::object();
    const bool official = a.type == static_cast<int>(AdapterType::kQQOfficial);
    const bool milky = a.type == static_cast<int>(AdapterType::kMilky);
    const bool builtinLogin = a.type == static_cast<int>(AdapterType::kOpenOPQ);
    const J opq = builtinLogin && cfg.contains("openopq") && cfg["openopq"].is_object() ? cfg["openopq"] : J::object();
    const char* typeStr = adapterTypeToString(static_cast<AdapterType>(a.type));
    const std::string heartApiKey = cfg.value("heartApiKey", std::string());
    return J{
        {"id", std::to_string(a.id)},
        {"name", a.name},
        {"type", std::string(typeStr) == "unknown" ? "onebot_v11" : typeStr},
        {"connectionMode", milky ? "forward_ws" : a.connectionMode == 0 ? "forward_ws" : a.connectionMode == 1 ? "reverse_ws" : "http"},
        {"endpoint", a.endpoint},
        {"eventEndpoint", milky ? cfg.value("eventEndpoint", cfg.value("event_endpoint", std::string())) : std::string()},
        {"accessToken", official || builtinLogin ? "" : a.accessToken},
        {"appId", official && cfg.is_object() ? cfg.value("appId", std::string()) : std::string()},
        {"qqNumber", official && cfg.is_object() ? cfg.value("qqNumber", std::string())
                     : builtinLogin ? opq.value("account", std::string()) : std::string()},
        {"openopqTransport", builtinLogin ? opq.value("transport", std::string(openopq::kTransportForward)) : std::string()},
        {"forceVerifyImageResource", official && cfg.is_object() ? cfg.value("forceVerifyImageResource", false) : false},
        {"subscribeGroupMemberEvents", official && cfg.is_object() ? cfg.value("subscribeGroupMemberEvents", false) : false},
        {"autoAcknowledgeInteractions", official && cfg.is_object() ? cfg.value("autoAcknowledgeInteractions", true) : true},
        {"qqRichReplies", official ? qq_rich::style(cfg.value("qqRichReplies", std::string("off"))) : "off"},
        {"qqInteractions", official ? qq_rich::interaction(cfg.value("qqInteractions", std::string("links"))) : "off"},
        {"qqReceiveMode", official ? storedReceiveMode(cfg) : "gateway"},
        {"personaSelection", cfg.value("personaSelection", std::string("all"))},
        {"selectablePersonaIds", cfg.value("selectablePersonaIds", J::array())},
        {"defaultPersonaId", cfg.value("defaultPersonaId", 0)},
        {"heartApiKeyConfigured", !heartApiKey.empty()},
        {"heartApiKeyTail", heartApiKey.size() > 4 ? heartApiKey.substr(heartApiKey.size() - 4) : std::string()},
        {"enabled", a.enabled},
        {"status", "disconnected"},
        {"lastActive", lastActive.empty() ? J(nullptr) : J(lastActive)},
        {"createdAt", "2026-06-14T00:00:00.000Z"}
    };
}

static void injectLiveAdapterFields(J& j, const AdapterPtr& adapter) {
    if (!adapter) return;
    if (j["name"] == "") j["name"] = adapter->name();
    j["loginId"] = adapter->getLoginId();
    j["loginName"] = adapter->getLoginName();
    if (auto official = std::dynamic_pointer_cast<QQOfficialAdapter>(adapter)) {
        if (!official->displayQQ().empty()) j["qqNumber"] = official->displayQQ();
        j["shareUrl"] = official->shareUrl();
        j["avatarUrl"] = official->loginAvatar();
    }
}

static J adapterToConfigJson(const AdapterRow& a) {
    J extra = J::parse(a.config, nullptr, false); if (!extra.is_object()) extra = J::object();
    J out{{"id", a.id}, {"name", a.name}, {"type", adapterTypeToString(static_cast<AdapterType>(a.type))},
          {"connection_mode", a.type == static_cast<int>(AdapterType::kMilky) ? "forward_ws" : a.connectionMode == 1 ? "reverse_ws" : a.connectionMode == 2 ? "http" : "forward_ws"},
          {"endpoint", a.endpoint}, {"access_token", a.accessToken}, {"enabled", a.enabled},
          {"heart_api_key", extra.value("heartApiKey", std::string())}};
    out["persona_selection"] = extra.value("personaSelection", std::string("all"));
    out["selectable_persona_ids"] = extra.value("selectablePersonaIds", J::array());
    out["default_persona_id"] = extra.value("defaultPersonaId", 0);
    if (a.type == static_cast<int>(AdapterType::kQQOfficial)) {
        out["app_id"] = extra.value("appId", std::string());
        out["app_secret"] = extra.value("appSecret", std::string());
        out["qq_number"] = extra.value("qqNumber", std::string());
        out["force_verify_image_resource"] = extra.value("forceVerifyImageResource", false);
        out["subscribe_group_member_events"] = extra.value("subscribeGroupMemberEvents", false);
        out["auto_acknowledge_interactions"] = extra.value("autoAcknowledgeInteractions", true);
        out["qq_rich_replies"] = extra.value("qqRichReplies", std::string("off"));
        out["qq_interactions"] = extra.value("qqInteractions", std::string("links"));
        out["receive_mode"] = storedReceiveMode(extra);
    }
    if (a.type == static_cast<int>(AdapterType::kMilky)) {
        out["event_endpoint"] = extra.value("eventEndpoint", extra.value("event_endpoint", std::string()));
    }
    if (a.type == static_cast<int>(AdapterType::kOpenOPQ) && extra.contains("openopq") && extra["openopq"].is_object()) {
        const J& opq = extra["openopq"];
        out["openopq"] = J{{"account", opq.value("account", std::string())}, {"console_port", opq.value("consolePort", 0)},
                           {"transport", opq.value("transport", std::string(openopq::kTransportForward))}};
    }
    return out;
}

static void updateAdapterPersonaPolicy(J& target, const J& source,
                                       bool useConfigNames = false) {
    const char* policyKey = useConfigNames ? "persona_selection" : "personaSelection";
    const char* idsKey = useConfigNames ? "selectable_persona_ids" : "selectablePersonaIds";
    const char* defaultKey = useConfigNames ? "default_persona_id" : "defaultPersonaId";
    if (source.contains(policyKey)) {
        const std::string policy = source.at(policyKey).get<std::string>();
        if (policy != "all" && policy != "selected" && policy != "none")
            throw std::runtime_error("Invalid persona selection policy");
        target["personaSelection"] = policy;
    }
    if (source.contains(idsKey)) {
        if (!source.at(idsKey).is_array()) throw std::runtime_error("Invalid persona allow-list");
        J ids = J::array();
        std::set<int> seen;
        for (const auto& value : source.at(idsKey)) {
            if (!value.is_number_integer() || value.get<int>() <= 0)
                throw std::runtime_error("Invalid persona id");
            if (seen.insert(value.get<int>()).second) ids.push_back(value);
        }
        target["selectablePersonaIds"] = std::move(ids);
    }
    if (source.contains(defaultKey)) {
        if (!source.at(defaultKey).is_number_integer() || source.at(defaultKey).get<int>() < 0)
            throw std::runtime_error("Invalid default persona id");
        target["defaultPersonaId"] = source.at(defaultKey);
    }
}

template <typename Storage>
static void persistAdaptersToConfig(Storage* st, ConfigManager& cfg) {
    static std::mutex exportMutex;
    std::lock_guard lock(exportMutex);
    J adapters = J::array();
    for (const auto& adapter : st->template get_all<AdapterRow>()) adapters.push_back(adapterToConfigJson(adapter));
    cfg.set<J>("adapters", adapters);
    if (!cfg.save()) throw std::runtime_error("适配器已变更，但写入 adapters.json 失败");
}

static AdapterPtr makeRuntimeAdapter(const AdapterRow& a) {
    if (a.type == static_cast<int>(AdapterType::kQQOfficial)) {
        J cfg = J::parse(a.config, nullptr, false);
        if (!cfg.is_object()) cfg = J::object();
        auto adapter = std::make_shared<QQOfficialAdapter>(std::to_string(a.id));
        adapter->configure({{"name", a.name}, {"appId", cfg.value("appId", std::string())},
                            {"appSecret", cfg.value("appSecret", std::string())},
                            {"qqNumber", cfg.value("qqNumber", std::string())},
                            {"forceVerifyImageResource", cfg.value("forceVerifyImageResource", false)},
                            {"subscribeGroupMemberEvents", cfg.value("subscribeGroupMemberEvents", false)},
                            {"autoAcknowledgeInteractions", cfg.value("autoAcknowledgeInteractions", true)},
                            {"qqRichReplies", cfg.value("qqRichReplies", std::string("off"))},
                            {"qqInteractions", cfg.value("qqInteractions", std::string("links"))},
                            {"receiveMode", storedReceiveMode(cfg)},
                            {"message_format", cfg.value("message_format", std::string())}});
        return adapter;
    }
    if (a.type == static_cast<int>(AdapterType::kMilky)) {
        J cfg = J::parse(a.config, nullptr, false); if (!cfg.is_object()) cfg = J::object();
        auto adapter = std::make_shared<MilkyAdapter>(std::to_string(a.id));
        adapter->configure({{"name", a.name}, {"endpoint", a.endpoint}, {"accessToken", a.accessToken},
                            {"connectionMode", "forward_ws"},
                            {"eventEndpoint", cfg.value("eventEndpoint", cfg.value("event_endpoint", std::string()))},
                            {"message_format", cfg.value("message_format", std::string())}});
        return adapter;
    }
    if (a.type == static_cast<int>(AdapterType::kDiscord)) {
        J cfg = J::parse(a.config, nullptr, false);
        if (!cfg.is_object()) cfg = J::object();
        auto adapter = std::make_shared<DiscordAdapter>(std::to_string(a.id));
        adapter->configure({{"name", a.name}, {"token", a.accessToken},
                            {"message_format", cfg.value("message_format", std::string())}});
        return adapter;
    }
    if (a.type == static_cast<int>(AdapterType::kKook)) {
        J cfg = J::parse(a.config, nullptr, false);
        if (!cfg.is_object()) cfg = J::object();
        auto adapter = std::make_shared<KookAdapter>(std::to_string(a.id));
        adapter->configure({{"name", a.name}, {"token", a.accessToken},
                            {"message_format", cfg.value("message_format", std::string())}});
        return adapter;
    }
    if (a.type == static_cast<int>(AdapterType::kOpenOPQ)) {
        J cfg = J::parse(a.config, nullptr, false);
        if (!cfg.is_object()) cfg = J::object();
        J opq = cfg.value("openopq", J::object());
        if (!opq.is_object()) opq = J::object();
        auto adapter = std::make_shared<OpenOpqAdapter>(std::to_string(a.id));
        adapter->configure({{"name", a.name}, {"endpoint", a.endpoint}, {"accessToken", a.accessToken},
                            {"heartApiKey", cfg.value("heartApiKey", std::string())},
                            {"account", opq.value("account", std::string())},
                            {"consolePort", opq.value("consolePort", 0)},
                            {"transport", opq.value("transport", std::string(openopq::kTransportForward))},
                            {"message_format", cfg.value("message_format", std::string())}});
        return adapter;
    }
    auto adapter = std::make_shared<OneBotV11Adapter>(std::to_string(a.id));
    J cfg = J::parse(a.config, nullptr, false);
    if (!cfg.is_object()) cfg = J::object();
    std::string mode = (a.connectionMode == 1) ? "reverse_ws" : (a.connectionMode == 2) ? "http" : "forward_ws";
    adapter->configure({{"name", a.name}, {"endpoint", a.endpoint},
                        {"accessToken", a.accessToken}, {"connectionMode", mode},
                        {"message_format", cfg.value("message_format", std::string())}});
    return adapter;
}

static void applyScopedAdapterSettings(const AdapterPtr& adapter, ConfigManager& cfg) {
    if (!adapter) return;
    const auto resolved = scoped_settings::resolveSection(
        cfg.getAll(), "dice", adapter->platform(), adapter->id());
    adapter->setMessageFormatOverride(IAdapter::parseFormatOverride(
        resolved.value("message_format", std::string("traditional"))));
}

static J replyToJson(const ReplyRuleRow& r) {
    const std::string matchType = matchTypeToString(static_cast<MatchType>(r.matchType));
    // conditions[]: parse stored JSON, else synthesize from the legacy fields.
    J conditions = J::array();
    if (!r.conditions.empty()) {
        try { J a = J::parse(r.conditions); if (a.is_array()) conditions = a; } catch (...) {}
    }
    if (conditions.empty())
        conditions.push_back(J{{"type", matchType}, {"content", r.matchContent}});
    // results[]: parse stored JSON, else the single replyContent.
    J results = J::array();
    if (!r.results.empty()) {
        try { J a = J::parse(r.results); if (a.is_array()) results = a; } catch (...) {}
    }
    if (results.empty()) results.push_back(r.replyContent);
    std::vector<std::string> resultTexts;
    std::vector<int> resultWeights;
    reply_definition::decodeResults(results, resultTexts, resultWeights);
    return J{
        {"id", std::to_string(r.id)},
        {"matchType", matchType},
        {"matchContent", r.matchContent},
        {"replyContent", resultTexts.empty() ? "" : resultTexts.front()},
        {"conditions", conditions},
        {"logic", r.logic == "and" ? "and" : "or"},
        {"results", resultTexts},
        {"resultWeights", resultWeights},
        {"legacyReferences", reply_definition::legacyReferences(results)},
        {"sealTemplate", reply_definition::sealTemplate(results)},
        {"priority", r.priority},
        {"enabled", r.enabled},
        {"prob", r.prob},
        {"cooldownSec", r.cooldownSec},
        {"scopeMode", r.scopeMode},
        {"scopeIds", r.scopeIds},
        {"cooldownNotice", r.cooldownNotice},
        {"dayLimit", r.dayLimit},
        {"dayLimitNotice", r.dayLimitNotice},
        {"scopeUsersMode", r.scopeUsersMode},
        {"scopeUsers", r.scopeUsers},
        {"channelScope", r.channelScope},
        {"channelTarget", r.channelTarget},
        {"createdAt", r.createdAt.empty() ? "2026-06-14T00:00:00.000Z" : r.createdAt},
        {"updatedAt", r.updatedAt.empty() ? "2026-06-14T00:00:00.000Z" : r.updatedAt}
    };
}

// Host CPU / memory / disk snapshot for the dashboard server-info panel and the
// /api/system/sysinfo poll. The background sampler owns gather(); requests read
// its latest snapshot instead of blocking ~120ms to measure CPU themselves.
static J sysInfoJson(const std::string& databasePath) {
    auto& sampler = dice::sysinfo::HistorySampler::instance();
    sampler.start(std::filesystem::u8path(databasePath));
    const auto si = sampler.latest();
    J disks = J::array();
    for (const auto& d : si.disks) {
        disks.push_back(J{
            {"path", d.path}, {"mount", d.mount}, {"label", d.label}, {"fs", d.fs}, {"model", d.model},
            {"total_gb", d.totalGB}, {"used_gb", d.usedGB}, {"load", d.loadPct},
        });
    }
    J snapshot{
        {"os", si.os}, {"os_id", si.osId},
        {"cpu_model", si.cpuModel}, {"cpu_cores", si.cpuCores}, {"cpu_physical", si.cpuPhysical},
        {"cpu_mhz", si.cpuMhz}, {"cpu_load", si.cpuLoadPct},
        {"mem_total_mb", si.memTotalMB}, {"mem_used_mb", si.memUsedMB}, {"mem_load", si.memLoadPct},
        {"mem_speed_mhz", si.memSpeedMhz}, {"proc_mem_mb", si.procMemMB},
        {"proc_virtual_mb", si.procVirtualMB ? J(*si.procVirtualMB) : J(nullptr)},
        {"disks", disks},
    };
    snapshot.update(sysinfo::resourceJson(si.memory, si.host));
    return snapshot;
}

// ═══════════════════════════════════════════════════════════════
// Public: register all API routes on the Drogon app
// ═══════════════════════════════════════════════════════════════

inline void registerNetworkInfoRoutes(NetworkInfoService& networkInfo) {
    drogon::app().registerHandler("/api/system/network-info", [&networkInfo](Req, CB&& cb) {
        jsonReply(ok(networkInfo.snapshot().json()), std::move(cb));
    }, {drogon::Get});
    drogon::app().registerHandler("/api/system/network-info/refresh", [&networkInfo](Req, CB&& cb) {
        const bool accepted = networkInfo.refresh();
        auto result = networkInfo.snapshot().json(); result["accepted"] = accepted;
        jsonReply(ok(result), std::move(cb));
    }, {drogon::Post});
}
inline void registerApiRoutes(Database& db, ConfigManager& cfg, AdapterManager& adapterMgr,
                              DiceEngine& engine, CardDeck& cardDeck, ReplyManager& replyMgr, I18n& i18n,
                              JsPluginManager& jsMod, LuaPluginManager& luaMod,
                              CausalRuleManager& causalMgr, CooldownManager& cooldownMgr,
                              CounterStore& counterStore, PersonaManager& personaMgr,
                              update::UpdateService& updateService, CommandRouter& cmdRouter) {
    auto& app = drogon::app();
    // Collect host history from startup, so the dashboard has it before anyone opens it.
    dice::sysinfo::HistorySampler::instance().start(std::filesystem::u8path(db.path()));
    auto* st = db.getStorage();
    auto* lst = db.getLogStorage();   // game_logs / game_log_messages live in logs.db

    // ── System ────────────────────────────────────────────────
    app.registerHandler("/api/feedback", [&cmdRouter](Req req, CB&& cb) {
        auto request = req->method()==drogon::Get ? J{{"action","list"}} :
            (req->body().size() <= 5*1024*1024 ? J::parse(req->body(),nullptr,false) : J{});
        if (!request.is_object()) { jsonReply(fail("invalid"),std::move(cb)); return; }
        auto result = cmdRouter.feedbackCenter().panel(request);
        jsonReply(result.contains("error") ? fail(result["error"].get<std::string>()) : ok(result),std::move(cb));
    }, {drogon::Get, drogon::Post});

    app.registerHandler("/api/system/status", [](Req, CB&& cb) {
        std::string bn = std::to_string(buildNumber());
        while (bn.size() < 3) bn = "0" + bn;
        jsonReply(ok(J{
            {"status","running"},
            {"version",versionString()},
            {"prerelease",isPrerelease()},
            {"buildNumber",bn},
            {"buildTime",buildTime()},
            {"api_level", kApiLevel},
            {"min_client_api_level", kMinClientApiLevel},
            {"uptime", static_cast<int>(std::time(nullptr) - utils::getStartupEpoch())}
        }), std::move(cb));
    }, {drogon::Get});

    // Disk traversal is on demand only. Keep it off the request loop and
    // serialize scans and cleanup across all connected clients.
    app.registerHandler("/api/system/storage", [&db](Req req, CB&& cb) {
        J request = nullptr;
        if (req->method() == drogon::Post) {
            if (req->body().size() > 1024 ||
                !(request = J::parse(req->body(), nullptr, false)).is_object()) {
                jsonReply(fail("Invalid cleanup request"), std::move(cb));
                return;
            }
        }
        static std::atomic_bool busy{false};
        if (busy.exchange(true)) {
            jsonReply(fail("Storage scan in progress"), std::move(cb));
            return;
        }
        std::thread([dbPath = db.path(), request = std::move(request), cb = std::move(cb)]() mutable {
            J result;
            try {
                result = ok(storage_usage::scan({std::filesystem::current_path(),
                    std::filesystem::u8path(dbPath), storage_usage::coreBinary()}, request));
            } catch (const std::invalid_argument&) {
                result = fail("Invalid cleanup request");
            } catch (...) {
                result = fail("Storage scan failed");
            }
            busy = false;
            drogon::app().getLoop()->queueInLoop([cb = std::move(cb), result = std::move(result)]() mutable {
                jsonReply(result, std::move(cb));
            });
        }).detach();
    }, {drogon::Get, drogon::Post});

    // Release 更新：检查和下载均在后台工作线程执行，API 立即返回状态。
    app.registerHandler("/api/system/update", [&updateService](Req req, CB&& cb) {
        if (req->method() == drogon::Get) {
            jsonReply(ok(updateService.status()), std::move(cb));
            return;
        }
        try {
            const J body = J::parse(req->getBody());
            std::string error;
            if (!updateService.updateSettings(body, error)) {
                jsonReply(fail(error), std::move(cb));
                return;
            }
            updateService.tick();
            jsonReply(ok(updateService.status()), std::move(cb));
        } catch (const std::exception& e) {
            jsonReply(fail(e.what()), std::move(cb));
        }
    }, {drogon::Get, drogon::Put});

    app.registerHandler("/api/system/update/check", [&updateService](Req, CB&& cb) {
        std::string error;
        if (!updateService.requestCheck(true, error)) {
            jsonReply(fail(error), std::move(cb));
            return;
        }
        jsonReply(ok(updateService.status()), std::move(cb));
    }, {drogon::Post});

    app.registerHandler("/api/system/update/download", [&updateService](Req, CB&& cb) {
        std::string error;
        if (!updateService.requestDownload(error)) {
            jsonReply(fail(error), std::move(cb));
            return;
        }
        jsonReply(ok(updateService.status()), std::move(cb));
    }, {drogon::Post});

    app.registerHandler("/api/system/update/install", [&updateService](Req, CB&& cb) {
        std::string error;
        if (!updateService.requestInstall(error)) {
            jsonReply(fail(error), std::move(cb));
            return;
        }
        jsonReply(ok(updateService.status()), std::move(cb));
    }, {drogon::Post});

    app.registerHandler("/api/system/update/cancel", [&updateService](Req, CB&& cb) {
        std::string error;
        if (!updateService.requestCancelDownload(error)) {
            jsonReply(fail(error), std::move(cb));
            return;
        }
        jsonReply(ok(updateService.status()), std::move(cb));
    }, {drogon::Post});

    app.registerHandler("/api/system/update/pending", [&updateService](Req, CB&& cb) {
        std::string error;
        if (!updateService.clearPending(error)) {
            jsonReply(fail(error), std::move(cb));
            return;
        }
        jsonReply(ok(updateService.status()), std::move(cb));
    }, {drogon::Delete});
    // ── JS 插件管理 ────────────────────────────────────────────
    // Management for plugins/js/*.js: list / upload / toggle / delete / reload.
    static auto pluginsJson = [](JsPluginManager& jm) {
        auto allCfg = jm.configs();   // metadata for register*Config items
        J arr = J::array();
        for (auto& p : jm.listAll()) {
            // Attach this plugin's config items (with current values) so the WebUI
            // can render an editable form per plugin.
            J cfgs = J::array();
            for (auto& c : allCfg) {
                if (c.file != p.file) continue;
                J item = J{{"ext", c.ext}, {"key", c.key}, {"type", c.type},
                           {"default", c.def}, {"description", c.description},
                           {"value", jm.kvGet(jm.configKey(c.ext, c.key), c.def)}};
                if (!c.optionsJson.empty()) {
                    try { item["options"] = J::parse(c.optionsJson); } catch (...) {}
                }
                cfgs.push_back(item);
            }
            // language from extension (strip a trailing .disabled first)
            std::string fn = p.file;
            if (fn.size() > 9 && fn.substr(fn.size() - 9) == ".disabled") fn = fn.substr(0, fn.size() - 9);
            std::string lang = "js";
            if (fn.size() > 4 && fn.substr(fn.size() - 4) == ".lua") lang = "lua";
            else if (fn.size() > 3 && fn.substr(fn.size() - 3) == ".py") lang = "python";
            J item = J{{"name", p.name}, {"author", p.author}, {"version", p.version},
                       {"file", p.file}, {"description", p.desc}, {"lang", lang},
                       {"homepage", p.homepage}, {"updateUrl", p.updateUrl}, {"license", p.license},
                       {"commandList", p.commandList},
                       {"superseded", p.superseded}, {"supersededBy", p.supersededBy},
                       {"ruleCompat", p.ruleCompat}, {"inMod", p.inMod},
                       {"commands", p.commands}, {"enabled", p.enabled}, {"configs", cfgs}};
            if (auto owner = CommandRouter::pluginOwnerBundle("js:" + fn)) {
                item["ownerBundle"] = owner->first;
                item["ownerBundleFolder"] = owner->second;
            }
            arr.push_back(std::move(item));
        }
        return arr;
    };
    // Keep only the basename (defend against path traversal in filenames).
    static auto baseName = [](std::string f) -> std::string {
        auto p = f.find_last_of("/\\");
        return p == std::string::npos ? f : f.substr(p + 1);
    };
    // 按 UTF-8 构造路径：Windows 上 narrow ifstream/ofstream 把路径当系统码页(中文=GBK)，
    // 用它打开 UTF-8 的中文文件名会失败；改用 u8string 构造的 fs::path 即可正确开。
    static auto u8p = [](const std::string& s) {
        return std::filesystem::path(std::u8string(s.begin(), s.end()));
    };

    app.registerHandler("/api/plugins/js", [&jsMod](Req, CB&& cb) {
        jsonReply(ok(pluginsJson(jsMod)), std::move(cb));
    }, {drogon::Get});

    // Body: { items: [ { ext, key, value }, ... ] }. Saves plugin config values
    // (persisted to the JS KV store; plugins read them via get*Config). No reload
    // needed — get*Config reads live values.
    app.registerHandler("/api/plugins/js/config", [&jsMod](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            if (!j.contains("items") || !j["items"].is_array()) { jsonReply(fail("items[] required"), std::move(cb)); return; }
            int n = 0;
            for (auto& it : j["items"]) {
                std::string ext = it.value("ext", std::string());
                std::string key = it.value("key", std::string());
                if (ext.empty() || key.empty()) continue;
                std::string val;
                if (it.contains("value")) {
                    val = it["value"].is_string() ? it["value"].get<std::string>() : it["value"].dump();
                }
                jsMod.setConfig(ext, key, val);
                ++n;
            }
            jsonReply(ok(J{{"saved", n}, {"plugins", pluginsJson(jsMod)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Body: { file }. Fetches the plugin's @updateUrl and compares versions.
    app.registerHandler("/api/plugins/js/check-update", [&jsMod](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string file = baseName(j.value("file", std::string()));
            if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
            auto info = jsMod.checkUpdate(file);
            jsonReply(ok(J{{"ok", info.ok}, {"hasUpdate", info.hasUpdate},
                          {"current", info.current}, {"latest", info.latest},
                          {"updateUrl", info.updateUrl}, {"error", info.error}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Body: { file }. Downloads the latest from @updateUrl, overwrites, reloads.
    app.registerHandler("/api/plugins/js/update", [&jsMod](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string file = baseName(j.value("file", std::string()));
            if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
            std::string err;
            if (!jsMod.updatePlugin(file, err)) { jsonReply(fail(err.empty() ? "update failed" : err), std::move(cb)); return; }
            int n = jsMod.reload(jsMod.pluginDir().empty() ? "data/plugins/js" : jsMod.pluginDir());
            CommandRouter::reloadJsGameSystems(jsMod.gameSystemTemplates());   // JS 规则插件属性模板同步
            jsonReply(ok(J{{"loaded", n}, {"plugins", pluginsJson(jsMod)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    app.registerHandler("/api/plugins/js/reload", [&jsMod](Req, CB&& cb) {
        int n = jsMod.reload(jsMod.pluginDir().empty() ? "data/plugins/js" : jsMod.pluginDir());
        CommandRouter::reloadJsGameSystems(jsMod.gameSystemTemplates());
        jsonReply(ok(J{{"loaded", n}, {"plugins", pluginsJson(jsMod)}}), std::move(cb));
    }, {drogon::Post});

    // Body: { filename: "foo.js", content: "<js source>" }. Writes the file then reloads.
    app.registerHandler("/api/plugins/js/upload", [&cfg, &jsMod](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string fname = baseName(j.value("filename", std::string()));
            std::string content = j.value("content", std::string());
            if (fname.empty() || fname.size() < 4 || fname.substr(fname.size() - 3) != ".js") {
                jsonReply(fail("filename must end with .js"), std::move(cb)); return;
            }
            if (content.empty()) { jsonReply(fail("empty content"), std::move(cb)); return; }
            std::string verr;
            if (!dice::pluginverify::verify(cfg.get<std::string>("dice/plugin_verify_key", ""),
                                            content, j.value("signature", std::string()), verr)) {
                jsonReply(fail(verr), std::move(cb)); return;
            }
            std::string dir = jsMod.pluginDir().empty() ? "data/plugins/js" : jsMod.pluginDir();
            std::error_code ec; std::filesystem::create_directories(dir, ec);
            { std::ofstream f(std::filesystem::path(dir) / fname, std::ios::binary); f << content; }
            int n = jsMod.reload(dir);
            CommandRouter::reloadJsGameSystems(jsMod.gameSystemTemplates());   // JS 规则插件属性模板同步
            jsonReply(ok(J{{"loaded", n}, {"plugins", pluginsJson(jsMod)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Body: { file: "foo.js" | "foo.js.disabled", enabled: bool }. Renames + reloads.
    app.registerHandler("/api/plugins/js/toggle", [&jsMod](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string file = baseName(j.value("file", std::string()));
            bool enabled = j.value("enabled", true);
            if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
            std::string dir = jsMod.dirForFile(file);   // 文件可能在 data/mod
            namespace fs = std::filesystem;
            // Normalize to the base "*.js" name regardless of which form was sent.
            std::string base = file;
            if (base.size() > 9 && base.substr(base.size() - 9) == ".disabled") base = base.substr(0, base.size() - 9);
            fs::path on = fs::path(dir) / base, off = fs::path(dir) / (base + ".disabled");
            std::error_code ec;
            if (enabled) { if (fs::exists(off)) fs::rename(off, on, ec); }
            else         { if (fs::exists(on))  fs::rename(on, off, ec); }
            if (ec) { jsonReply(fail(ec.message()), std::move(cb)); return; }
            int n = jsMod.reload(dir);
            CommandRouter::reloadJsGameSystems(jsMod.gameSystemTemplates());   // JS 规则插件属性模板同步
            jsonReply(ok(J{{"loaded", n}, {"plugins", pluginsJson(jsMod)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Body: { file: "foo.js" | "foo.js.disabled" }. Deletes the file then reloads.
    app.registerHandler("/api/plugins/js/delete", [&jsMod](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string file = baseName(j.value("file", std::string()));
            if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
            std::string dir = jsMod.dirForFile(file);   // 文件可能在 data/mod
            namespace fs = std::filesystem;
            std::error_code ec;
            fs::remove(fs::path(dir) / file, ec);  // remove exactly what was listed
            int n = jsMod.reload(dir);
            CommandRouter::reloadJsGameSystems(jsMod.gameSystemTemplates());   // JS 规则插件属性模板同步
            jsonReply(ok(J{{"loaded", n}, {"plugins", pluginsJson(jsMod)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 查看某插件存储的数据（ext.storage*，命名空间 ext:<ext.name>）。供详情页面板。
    // ext.name（注册名）可能 ≠ @name 显示名，故按文件解析其注册的 ext 名再并集。
    // GET ?file=<文件名> → { entries:[{ext,key,fullKey,value}], count }
    app.registerHandler("/api/plugins/js/storage", [&jsMod](Req req, CB&& cb) {
        std::string file = baseName(req->getParameter("file"));
        if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
        J entries = J::array();
        for (const auto& ext : jsMod.extNamesForFile(file)) {
            std::string ns = "ext:" + ext, prefix = ns + ":";
            for (auto& [k, v] : jsMod.kvByNamespace(ns)) {
                std::string shortKey = (k.rfind(prefix, 0) == 0) ? k.substr(prefix.size()) : k;
                entries.push_back(J{{"ext", ext}, {"key", shortKey}, {"fullKey", k}, {"value", v}});
            }
        }
        jsonReply(ok(J{{"count", entries.size()}, {"entries", entries}}), std::move(cb));
    }, {drogon::Get});

    // 清空某插件的存储数据（其注册的全部 ext:<name>）。POST { file }
    app.registerHandler("/api/plugins/js/storage/clear", [&jsMod](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string file = baseName(j.value("file", std::string()));
            if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
            int n = 0;
            for (const auto& ext : jsMod.extNamesForFile(file)) n += jsMod.kvClearNamespace("ext:" + ext);
            jsonReply(ok(J{{"removed", n}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Recording threshold is independent from each browser's display filter.
    app.registerHandler("/api/system/log-mode", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                if (!j.is_object()) { jsonReply(fail("log settings must be an object"), std::move(cb)); return; }
                if (j.contains("raw") && !j["raw"].is_boolean()) { jsonReply(fail("raw must be a boolean"), std::move(cb)); return; }
                if (j.contains("level")) {
                    if (!j["level"].is_string() || !validLogLevel(j["level"].get<std::string>())) {
                        jsonReply(fail("日志级别必须是 trace、debug、info、success、warn 或 error"), std::move(cb)); return;
                    }
                    cfg.set<std::string>("server/log_level", j["level"].get<std::string>());
                }
                if (j.contains("raw")) {
                    if (!j["raw"].is_boolean()) { jsonReply(fail("raw must be a boolean"), std::move(cb)); return; }
                    const bool raw = j["raw"].get<bool>();
                    OneBotV11Adapter::s_rawEventLog = raw;
                    cfg.set<bool>("log/raw_events", raw);
                }
                if (!cfg.save()) { jsonReply(fail("日志设置保存失败"), std::move(cb)); return; }
                configureLogger(cfg.getAll());
            }
            std::string level(logLevelName(logRecordingLevel()));
            std::transform(level.begin(), level.end(), level.begin(), [](unsigned char c) { return std::tolower(c); });
            jsonReply(ok(J{{"raw", OneBotV11Adapter::s_rawEventLog.load()}, {"level", level}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 自响应消息（用骰娘账号自身发指令自控）。热更新到适配器静态开关。
    app.registerHandler("/api/system/respond-self", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                bool en = j.value("enabled", false);
                OneBotV11Adapter::s_respondSelf = en;
                cfg.set<bool>("dice/respond_self", en);
                cfg.save();
            }
            jsonReply(ok(J{{"enabled", OneBotV11Adapter::s_respondSelf.load()}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // AI 模型管理（配置 dice/ai）。GET 取配置；PUT 规范化后保存。
    app.registerHandler("/api/system/ai", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                std::lock_guard lock(dice::ai::settingsMutex());
                auto j = dice::ai::mergeSettings(cfg.get<J>("dice/ai", J::object()), J::parse(req->body()));
                J out = J::object();
                out["enabled"] = j.value("enabled", false);
                // 提供商：Base URL + API Key 只填一次，供多个模型共用。
                J ps = J::array();
                std::set<std::string> providerIds;
                if (j.contains("providers") && j["providers"].is_array()) {
                    for (auto& p : j["providers"]) {
                        if (!p.is_object()) continue;
                        std::string id = p.value("id", std::string());
                        if (id.empty() || providerIds.count(id)) id = "p" + drogon::utils::genRandomString(8);
                        providerIds.insert(id);
                        ps.push_back(J{{"id", id}, {"name", p.value("name", std::string())},
                                       {"base_url", p.value("base_url", std::string())},
                                       {"api_key", p.value("api_key", std::string())},
                                       {"enabled", p.value("enabled", true)}});
                    }
                }
                out["providers"] = ps;
                J ms = J::array();
                if (j.contains("models") && j["models"].is_array()) {
                    for (auto& m : j["models"]) {
                        if (!m.is_object()) continue;
                        J mm = J::object();
                        std::string id = m.value("id", std::string());
                        if (id.empty()) id = "m" + drogon::utils::genRandomString(8);
                        mm["id"] = id;
                        mm["name"] = m.value("name", std::string());
                        std::string pid = m.value("provider_id", std::string());
                        mm["provider_id"] = providerIds.count(pid) ? pid : std::string();
                        mm["model"] = m.value("model", std::string());
                        const bool embedding = m.value("kind", std::string("chat")) == "embedding";
                        mm["kind"] = embedding ? "embedding" : "chat";
                        mm["vision"] = !embedding && m.value("vision", false);
                        mm["enabled"] = m.value("enabled", true);
                        mm.update(dice::ai::normalizeModelOptions(m));
                        mm["token_limit"] = m.value("token_limit", (long long)0);
                        mm["cost_limit"] = m.value("cost_limit", 0.0);
                        // Preserve existing usage stats (don't reset on WebUI save)
                        auto existing = cfg.get<json>("dice/ai/models", json::array());
                        for (auto& em : existing) { if (em.is_object() && em.value("id", std::string()) == id) { mm["used_tokens"] = em.value("used_tokens", (long long)0); mm["used_cost"] = em.value("used_cost", 0.0); break; } }
                        ms.push_back(mm);
                    }
                }
                out["models"] = ms;
                out["usages"] = dice::ai::normalizeUsages(j.value("usages", J::object()), ms);
                out["knowledge"] = dice::kb::normalizeSettings(j.contains("knowledge") ? j["knowledge"]
                    : cfg.get<J>("dice/ai/knowledge", J::object()));
                // 语音识别（模型由用途分配决定）。
                J spj = (j.contains("speech") && j["speech"].is_object()) ? j["speech"] : J::object();
                out["speech"] = J{{"enabled", spj.value("enabled", false)}};
                // 覆盖范围规范化（roll/deck/fun/custom/plugin）。
                auto normCov = [](const J& src, bool defRoll, bool defOthers) {
                    const J& cv = (src.contains("cov") && src["cov"].is_object()) ? src["cov"] : J::object();
                    return J{{"roll", cv.value("roll", defRoll)}, {"deck", cv.value("deck", defOthers)},
                             {"fun", cv.value("fun", defOthers)}, {"custom", cv.value("custom", defOthers)},
                             {"plugin", cv.value("plugin", defOthers)}};
                };
                // 全局请求参数。
                J prm = (j.contains("params") && j["params"].is_object()) ? j["params"] : J::object();
                out["params"] = J{
                    {"temperature", prm.value("temperature", 0.7)},
                    {"top_p", prm.value("top_p", 1.0)},
                    {"max_tokens", prm.value("max_tokens", (long long)1024)},
                    {"frequency_penalty", prm.value("frequency_penalty", 0.0)},
                    {"presence_penalty", prm.value("presence_penalty", 0.0)}
                };
                // 润色配置（enabled / mode text|rp / persona / cov）；模型由用途分配决定。
                J pj = (j.contains("polish") && j["polish"].is_object()) ? j["polish"] : J::object();
                std::string pmode = pj.value("mode", std::string("text"));
                if (pmode != "text" && pmode != "rp") pmode = "text";
                out["polish"] = J{
                    {"enabled", pj.value("enabled", false)},
                    {"mode", pmode},
                    {"persona", pj.value("persona", std::string())},
                    {"prompt", pj.value("prompt", std::string())},   // 可编辑系统提示词（空=内置默认）
                    {"cov", normCov(pj, true, false)}
                };
                // 翻译配置（enabled / cov / 自定义语言列表）；模型由用途分配决定。
                J tj = (j.contains("translate") && j["translate"].is_object()) ? j["translate"] : J::object();
                J langs = J::array();
                if (tj.contains("langs") && tj["langs"].is_array()) {
                    for (auto& l : tj["langs"]) {
                        if (!l.is_object()) continue;
                        std::string nm = l.value("name", std::string());
                        if (nm.empty()) continue;
                        J kws = J::array();
                        if (l.contains("keywords") && l["keywords"].is_array())
                            for (auto& kw : l["keywords"])
                                if (kw.is_string() && !kw.get<std::string>().empty()) kws.push_back(kw);
                        langs.push_back(J{{"name", nm}, {"keywords", kws}});
                    }
                }
                out["translate"] = J{
                    {"enabled", tj.value("enabled", false)},
                    {"prompt", tj.value("prompt", std::string())},   // 可编辑翻译提示词（{lang} 占位，空=内置默认）
                    {"cov", normCov(tj, true, true)},
                    {"langs", langs}
                };
                // 智能化阶段A：对话配置。
                J chj = (j.contains("chat") && j["chat"].is_object()) ? j["chat"] : J::object();
                J ckws = J::array();
                if (chj.contains("keywords") && chj["keywords"].is_array())
                    for (auto& kw : chj["keywords"])
                        if (kw.is_string() && !kw.get<std::string>().empty()) ckws.push_back(kw);
                J cfilters = J::array();   // 用户自定义过滤词
                if (chj.contains("filters") && chj["filters"].is_array())
                    for (auto& fw : chj["filters"])
                        if (fw.is_string() && !fw.get<std::string>().empty()) cfilters.push_back(fw);
                int sprob = chj.value("standby_prob", 0); if (sprob < 0) sprob = 0; if (sprob > 100) sprob = 100;
                out["chat"] = J{
                    {"enabled", chj.value("enabled", false)},
                    {"persona", chj.value("persona", std::string())},
                    {"prompt", chj.value("prompt", std::string())},
                    {"at_bot", chj.value("at_bot", true)},
                    {"keywords", ckws},
                    {"standby_prob", sprob},
                    {"decision", chj.value("decision", false)},   // 待机搭话前先问决策模型
                    {"context_rounds", chj.value("context_rounds", (long long)10)},
                    {"max_chars", chj.value("max_chars", (long long)200)},
                    {"cooldown_sec", chj.value("cooldown_sec", (long long)5)},
                    {"reply_at", chj.value("reply_at", false)},
                    {"reaction_enabled", chj.value("reaction_enabled", false)},
                    {"no_emoji", chj.value("no_emoji", true)},   // 默认不发 emoji
                    {"filters", cfilters}                        // 用户自定义过滤词
                };
                // 智能化阶段B/C：记忆配置（memory.short 滚动摘要 + memory.long 长期事实向量检索）。
                J mmj = (j.contains("memory") && j["memory"].is_object()) ? j["memory"] : J::object();
                J msh = (mmj.contains("short") && mmj["short"].is_object()) ? mmj["short"] : J::object();
                int mrounds = msh.value("rounds", 20); if (mrounds < 4) mrounds = 4; if (mrounds > 200) mrounds = 200;
                int mmax = msh.value("max_chars", 400); if (mmax < 80) mmax = 80; if (mmax > 2000) mmax = 2000;
                J mlo = (mmj.contains("long") && mmj["long"].is_object()) ? mmj["long"] : J::object();
                int mtopk = mlo.value("top_k", 4); if (mtopk < 1) mtopk = 1; if (mtopk > 20) mtopk = 20;
                double msim = mlo.value("min_similarity", 0.75); if (msim < 0) msim = 0; if (msim > 1) msim = 1;
                int mcap = mlo.value("max_facts", 300); if (mcap < 20) mcap = 20; if (mcap > 5000) mcap = 5000;
                out["memory"] = J{
                    {"short", J{
                        {"enabled", msh.value("enabled", false)},
                        {"rounds", (long long)mrounds},
                        {"max_chars", (long long)mmax},
                        {"summary_prompt", msh.value("summary_prompt", std::string())}
                    }},
                    {"long", J{
                        {"enabled", mlo.value("enabled", false)},
                        {"top_k", (long long)mtopk},
                        {"min_similarity", msim},
                        {"max_facts", (long long)mcap},
                        {"extract_prompt", mlo.value("extract_prompt", std::string())}
                    }}
                };
                // 智能化阶段D：工具调用配置（function-calling 掷骰/抽牌/查卡）。
                J tlj = (j.contains("tools") && j["tools"].is_object()) ? j["tools"] : J::object();
                int tmr = tlj.value("max_rounds", 3); if (tmr < 1) tmr = 1; if (tmr > 6) tmr = 6;
                out["tools"] = J{
                    {"enabled", tlj.value("enabled", false)},
                    {"roll_dice", tlj.value("roll_dice", true)},
                    {"draw_deck", tlj.value("draw_deck", true)},
                    {"get_attr", tlj.value("get_attr", true)},
                    {"set_attr", tlj.value("set_attr", false)},        // AI深化：写卡（默认关，有风险）
                    {"run_command", tlj.value("run_command", true)},   // 
                    {"search_help", tlj.value("search_help", true)},   // 
                    {"max_rounds", (long long)tmr}
                };
                // 智能化阶段E：NPC 扮演配置（enabled + list[]）。
                J npj = (j.contains("npc") && j["npc"].is_object()) ? j["npc"] : J::object();
                J npList = J::array();
                if (npj.contains("list") && npj["list"].is_array()) {
                    for (auto& np : npj["list"]) {
                        if (!np.is_object()) continue;
                        std::string nm = np.value("name", std::string());
                        if (nm.empty()) continue;
                        std::string nid = np.value("id", std::string());
                        if (nid.empty()) nid = "npc" + drogon::utils::genRandomString(8);
                        J trg = J::array();
                        if (np.contains("triggers") && np["triggers"].is_array())
                            for (auto& tg : np["triggers"])
                                if (tg.is_string() && !tg.get<std::string>().empty()) trg.push_back(tg);
                        npList.push_back(J{
                            {"id", nid}, {"name", nm},
                            {"persona", np.value("persona", std::string())},
                            {"knowledge", np.value("knowledge", std::string())},
                            {"triggers", trg},
                            {"model_id", np.value("model_id", std::string())},
                            {"group", np.value("group", std::string())},
                            {"enabled", np.value("enabled", true)},
                            {"mood_enabled", np.value("mood_enabled", false)}   // A1：情绪/关系记忆
                        });
                    }
                }
                out["npc"] = J{{"enabled", npj.value("enabled", false)}, {"list", npList}};
                // AI 白名单模式：开启后仅白名单群/私聊可用 AI（非白名单群 .ai on 也拒绝）。
                J wlj = (j.contains("whitelist") && j["whitelist"].is_object()) ? j["whitelist"] : J::object();
                J wlList = J::array();
                if (wlj.contains("list") && wlj["list"].is_array())
                    for (auto& e : wlj["list"]) {
                        if (!e.is_object()) continue;
                        std::string wid = e.value("id", std::string());
                        if (wid.empty()) continue;
                        wlList.push_back(J{{"platform", e.value("platform", std::string())}, {"id", wid},
                                           {"is_group", e.value("is_group", true)}, {"name", e.value("name", std::string())}});
                    }
                out["whitelist"] = J{{"enabled", wlj.value("enabled", false)}, {"list", wlList}};
                // 图像识别（多模态）配置。
                J vsj = (j.contains("vision") && j["vision"].is_object()) ? j["vision"] : J::object();
                out["vision"] = dice::aivision::normalizeSettings(vsj,
                    cfg.get<J>("dice/ai/vision", J::object()));
                cfg.set<J>("dice/ai", out);
                cfg.save();
            }
            J cur = cfg.get<J>("dice/ai", J::object());
            if (!cur.is_object()) cur = J::object();
            if (!cur.contains("enabled")) cur["enabled"] = false;
            if (!cur.contains("models") || !cur["models"].is_array()) cur["models"] = J::array();
            if (!cur.contains("providers") || !cur["providers"].is_array()) cur["providers"] = J::array();
            cur["usages"] = dice::ai::normalizeUsages(cur.value("usages", J::object()), cur["models"]);
            if (!cur.contains("speech") || !cur["speech"].is_object()) cur["speech"] = J{{"enabled", false}};
            cur["knowledge"] = dice::kb::normalizeSettings(cur.value("knowledge", J::object()));
            const J covRollOnly = J{{"roll", true}, {"deck", false}, {"fun", false}, {"custom", false}, {"plugin", false}};
            const J covAll = J{{"roll", true}, {"deck", true}, {"fun", true}, {"custom", true}, {"plugin", true}};
            if (!cur.contains("params") || !cur["params"].is_object())
                cur["params"] = J{{"temperature", 0.7}, {"top_p", 1.0}, {"max_tokens", 1024}, {"frequency_penalty", 0.0}, {"presence_penalty", 0.0}};
            if (!cur.contains("polish") || !cur["polish"].is_object())
                cur["polish"] = J{{"enabled", false}, {"mode", "text"}, {"persona", std::string()}, {"cov", covRollOnly}};
            else if (!cur["polish"].contains("cov")) cur["polish"]["cov"] = covRollOnly;
            if (!cur.contains("translate") || !cur["translate"].is_object())
                cur["translate"] = J{{"enabled", false}, {"cov", covAll}, {"langs", J::array()}};
            else if (!cur["translate"].contains("cov")) cur["translate"]["cov"] = covAll;
            if (!cur.contains("chat") || !cur["chat"].is_object())
                cur["chat"] = J{{"enabled", false}, {"persona", std::string()},
                                {"prompt", std::string()}, {"at_bot", true}, {"keywords", J::array()},
                                {"standby_prob", 0}, {"decision", false}, {"context_rounds", 10}, {"max_chars", 200},
                                {"cooldown_sec", 5}, {"reply_at", false}, {"no_emoji", true}, {"reaction_enabled", false}, {"filters", J::array()}};
            else { if (!cur["chat"].contains("reaction_enabled")) cur["chat"]["reaction_enabled"] = false;
                   if (!cur["chat"].contains("no_emoji")) cur["chat"]["no_emoji"] = true;
                   if (!cur["chat"].contains("filters")) cur["chat"]["filters"] = J::array(); }
            if (!cur.contains("memory") || !cur["memory"].is_object()) cur["memory"] = J::object();
            if (!cur["memory"].contains("short") || !cur["memory"]["short"].is_object())
                cur["memory"]["short"] = J{{"enabled", false}, {"rounds", 20}, {"max_chars", 400},
                                           {"summary_prompt", std::string()}};
            if (!cur["memory"].contains("long") || !cur["memory"]["long"].is_object())
                cur["memory"]["long"] = J{{"enabled", false}, {"top_k", 4}, {"min_similarity", 0.75}, {"max_facts", 300},
                                          {"extract_prompt", std::string()}};
            if (!cur.contains("tools") || !cur["tools"].is_object())
                cur["tools"] = J{{"enabled", false}, {"roll_dice", true}, {"draw_deck", true}, {"get_attr", true},
                                 {"set_attr", false}, {"run_command", true}, {"search_help", true}, {"max_rounds", 3}};
            else { if (!cur["tools"].contains("run_command")) cur["tools"]["run_command"] = true;
                   if (!cur["tools"].contains("search_help")) cur["tools"]["search_help"] = true;
                   if (!cur["tools"].contains("set_attr")) cur["tools"]["set_attr"] = false; }
            if (!cur.contains("npc") || !cur["npc"].is_object())
                cur["npc"] = J{{"enabled", false}, {"list", J::array()}};
            if (!cur.contains("whitelist") || !cur["whitelist"].is_object())
                cur["whitelist"] = J{{"enabled", false}, {"list", J::array()}};
            cur["vision"] = dice::aivision::normalizeSettings(cur.value("vision", J::object()));
            // 内置默认提示词（只读参考，供前端「载入默认」按钮填入编辑框）。
            cur["defaults"] = J{
                {"polish_text", dice::aipolish::defaultPromptText()},
                {"polish_rp", dice::aipolish::defaultPromptRp()},
                {"translate", dice::aitrans::defaultPrompt()},
                {"chat", dice::aichat::defaultPrompt()},
                {"summary", dice::aimemory::defaultSummaryPrompt()},
                {"extract", dice::aimemory::defaultExtractPrompt()},
                {"vision", dice::aivision::defaultPrompt()},
                {"decision", dice::aichat::defaultDecisionPrompt()}
            };
            jsonReply(ok(cur), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 智能化阶段B/C：查看/清空 AI 记忆。GET ?kind=summary|fact 列出群摘要或持久事实；
    // POST {scope_id} 立即折叠一批（摘要+抽取事实）；DELETE 清空（?scope_id= 限某群，
    // ?kind= 限类型，缺省清全部）。供 WebUI「群历史记忆」卡片查看与重置。
    app.registerHandler("/api/system/ai/memory", [&cfg, &db](Req req, CB&& cb) {
        try {
            auto* cst = db.getChatStorage();
            if (!cst) { jsonReply(fail("no chat store"), std::move(cb)); return; }
            if (req->method() == drogon::Put) {
                const auto j = J::parse(req->body());
                const auto id = j.at("id").get<int64_t>();
                auto row = cst->get<AiMemoryRow>(id);
                if (row.kind != "summary" && row.kind != "fact" && row.kind != "alias") throw std::invalid_argument("unsupported memory kind");
                const std::string text = j.at("content").get<std::string>();
                if (text.empty() || text.size() > 24000) throw std::invalid_argument("memory content must be 1-24000 bytes");
                if (j.value("previous_content", row.content) != row.content) throw std::invalid_argument("memory changed; reload before editing");
                auto meta = aimemory::metadata(row);
                if (row.kind == "alias") {
                    if (j.value("previous_approved", meta.value("approved",false)) != meta.value("approved",false))
                        throw std::runtime_error("term changed; reload before editing");
                    if (text.size() > 600) throw std::invalid_argument("meaning too long");
                    meta["approved"] = j.value("approved", meta.value("approved", false));
                }
                if (row.kind == "fact" && text != row.content) {
                    auto& previous = meta["previous"];
                    if (!previous.is_array()) previous = J::array();
                    if (previous.size() >= 20) previous.erase(previous.begin());
                    previous.push_back({{"text",row.content},{"source",row.refId}});
                }
                std::string embedding = row.embedding;
                if (row.kind == "fact" && text != row.content) {
                    auto result = dice::ai::embedFor(cfg, {text}, 30);
                    if (!result.ok || result.vectors.empty() || result.vectors[0].empty())
                        throw std::runtime_error("embedding failed; memory was not changed: " + result.error);
                    embedding = dice::ai::vecToJson(result.vectors[0]);
                }
                cst->transaction([&] {
                    cst->update_all(orm::set(orm::c(&AiMemoryRow::content) = text,
                        orm::c(&AiMemoryRow::embedding) = embedding, orm::c(&AiMemoryRow::metadata) = meta.dump(),
                        orm::c(&AiMemoryRow::refId) = (row.kind == "fact" && text != row.content ? int64_t(0) : row.refId),
                        orm::c(&AiMemoryRow::updatedAt) = (int64_t)std::time(nullptr)),
                        orm::where(orm::c(&AiMemoryRow::id) == id && orm::c(&AiMemoryRow::content) == row.content
                            && orm::c(&AiMemoryRow::metadata) == row.metadata));
                    if (!cst->changes()) throw std::runtime_error("memory changed; reload before editing");
                    if (row.kind == "alias" && meta.value("approved", false)) {
                        for (auto& other : cst->get_all<AiMemoryRow>(orm::where(orm::c(&AiMemoryRow::scopeId) == row.scopeId
                            && orm::c(&AiMemoryRow::kind) == row.kind && orm::c(&AiMemoryRow::id) != id))) {
                            auto m = aimemory::metadata(other);
                            if (m.value("approved",false) && m.value("term",std::string()) == meta.value("term",std::string())) {
                                m["approved"] = false;
                                other.metadata = m.dump(); cst->update(other);
                            }
                        }
                    }
                    return true;
                });
                jsonReply(ok(nullptr), std::move(cb)); return;
            }
            if (req->method() == drogon::Delete && !req->getParameter("id").empty()) {
                const auto id = std::stoll(req->getParameter("id"));
                auto row = cst->get<AiMemoryRow>(id);
                if (row.kind == "summary") {
                    // Keep the folding watermark so deleted content is not recreated from old messages.
                    cst->update_all(orm::set(orm::c(&AiMemoryRow::content) = std::string(),
                        orm::c(&AiMemoryRow::updatedAt) = (int64_t)std::time(nullptr)),
                        orm::where(orm::c(&AiMemoryRow::id) == id));
                } else if (row.kind == "fact" || row.kind == "alias") cst->remove<AiMemoryRow>(id);
                else throw std::invalid_argument("unsupported memory kind");
                jsonReply(ok(nullptr), std::move(cb)); return;
            }
            if (req->method() == drogon::Post) {
                // 立即为某群折叠一批历史（摘要 + 抽取事实，同步，可能阻塞 ~数十秒）。scope_id = "平台:群号"。
                auto j = J::parse(req->body());
                std::string sid = j.value("scope_id", std::string());
                auto pos = sid.find(':');
                if (pos == std::string::npos) { jsonReply(fail("bad scope_id"), std::move(cb)); return; }
                std::string plat = sid.substr(0, pos), gid = sid.substr(pos + 1);
                dice::aimemory::maybeFold(cfg, cst, plat, gid);
                long long factN = 0;
                try { factN = cst->count<AiMemoryRow>(orm::where(orm::c(&AiMemoryRow::kind) == std::string("fact")
                    and orm::c(&AiMemoryRow::scopeId) == sid)); } catch (...) {}
                jsonReply(ok(J{{"summary", dice::aimemory::currentSummary(cst, "group", sid)}, {"facts", factN}}), std::move(cb));
                return;
            }
            if (req->method() == drogon::Delete) {
                std::string sid = req->getParameter("scope_id");
                std::string kind = req->getParameter("kind");   // 空=summary+fact 都清
                try {
                    auto kindMatch = [&](const std::string& k) { return kind.empty() || kind == k; };
                    for (const std::string& k : {std::string("summary"), std::string("fact"), std::string("alias")}) {
                        if (!kindMatch(k)) continue;
                        if (sid.empty())
                            cst->remove_all<AiMemoryRow>(orm::where(orm::c(&AiMemoryRow::kind) == k));
                        else
                            cst->remove_all<AiMemoryRow>(orm::where(orm::c(&AiMemoryRow::kind) == k
                                and orm::c(&AiMemoryRow::scopeId) == sid));
                    }
                } catch (...) {}
                jsonReply(ok(nullptr), std::move(cb));
                return;
            }
            std::string kind = req->getParameter("kind"); if (kind.empty()) kind = "summary";
            std::string fsid = req->getParameter("scope_id");
            const auto detail = req->getParameter("id");
            J arr = J::array();
            try {
                std::vector<AiMemoryRow> rows;
                if (!detail.empty()) {
                    auto row = cst->get_pointer<AiMemoryRow>(std::stoll(detail));
                    if (row && row->kind == kind) rows.push_back(*row);
                } else rows = cst->get_all<AiMemoryRow>(
                    orm::where(orm::c(&AiMemoryRow::kind) == kind), orm::order_by(&AiMemoryRow::updatedAt).desc());
                for (auto& r : rows) {
                    if (!fsid.empty() && r.scopeId != fsid) continue;
                    if (kind == "summary" && r.content.empty()) continue;   // 仅做水位线的空摘要行不展示
                    J item = {{"id", r.id}, {"kind", r.kind}, {"scope", r.scope}, {"scope_id", r.scopeId}, {"content", r.content},
                              {"ref_id", r.refId}, {"updated_at", r.updatedAt}, {"hits", r.hits}};
                    if (r.kind == "fact" || r.kind == "alias") {
                        auto meta = aimemory::metadata(r);
                        if (detail.empty()) meta.erase("previous");
                        item["meta"] = meta;
                        if (!detail.empty() && r.refId > 0) {
                            auto source = cst->get_pointer<ChatMsgRow>(r.refId);
                            if (source && !source->recalled && source->platform + ":" + source->groupId == r.scopeId)
                                item["source"] = {{"sender",source->sender},{"text",aichat::truncateChars(aichat::cleanForAi(cfg,source->content),300)}};
                        }
                    }
                    arr.push_back(std::move(item));
                }
            } catch (...) {}
            jsonReply(ok(J{{"items", arr}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put, drogon::Post, drogon::Delete});

    // 连通性测试——用请求里给的模型配置（未保存也能测）或按 id 取已存模型，
    // 调一次 chat 返回样例回复 + 延迟 + token + 估算费用。不受总开关限制（便于配置时验证）。
    app.registerHandler("/api/system/ai/test", [&cfg](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            dice::ai::Model m;
            if (j.contains("model") && j["model"].is_object()) {
                m = dice::ai::modelFromJson(j["model"]);
                // 未保存的设置也能测：请求里带了提供商就用它，否则按 provider_id 查已存的。
                std::vector<dice::ai::Provider> provs;
                if (j.contains("provider") && j["provider"].is_object()) provs.push_back(dice::ai::providerFromJson(j["provider"]));
                else provs = dice::ai::providersOf(dice::ai::conf(cfg));
                dice::ai::resolveProvider(m, provs);
                m.enabled = true;
            } else if (j.contains("id")) {
                std::string id = j.value("id", std::string());
                for (auto& mm : dice::ai::models(cfg)) if (mm.id == id) { m = mm; break; }
            }
            std::string prompt = j.value("prompt", std::string("\xe7\x94\xa8\xe4\xb8\x80\xe5\x8f\xa5\xe8\xaf\x9d\xe5\x81\x9a\xe4\xb8\xaa\xe8\x87\xaa\xe6\x88\x91\xe4\xbb\x8b\xe7\xbb\x8d\xe3\x80\x82"));  // 用一句话做个自我介绍。
            if (m.kind == "embedding") {
                auto er = dice::ai::embed(cfg, m, std::vector<std::string>{prompt}, 30);
                std::string dim = er.ok && !er.vectors.empty() ? std::to_string(er.vectors[0].size()) : std::string();
                jsonReply(ok(J{{"ok", er.ok}, {"reply", er.ok ? "dim=" + dim : std::string()}, {"error", er.error},
                               {"latencyMs", 0}, {"promptTokens", er.totalTokens}, {"completionTokens", 0},
                               {"totalTokens", er.totalTokens}, {"cost", er.cost}}), std::move(cb));
                return;
            }
            dice::ai::PurposeScope purpose("test");
            auto r = dice::ai::chat(cfg, m, "You are a helpful assistant.", prompt, 128, 30);
            jsonReply(ok(J{
                {"ok", r.ok}, {"reply", r.reply}, {"error", r.error},
                {"latencyMs", r.latencyMs}, {"promptTokens", r.promptTokens},
                {"completionTokens", r.completionTokens}, {"totalTokens", r.totalTokens},
                {"cost", r.cost}
            }), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // ─── AI 知识库 ───────────────────────────────────────
    // 设置：GET/PUT 只读写 dice/ai.knowledge（不动其它 AI 设置）。
    app.registerHandler("/api/knowledge/settings", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                std::lock_guard lock(dice::ai::settingsMutex());
                cfg.set<J>("dice/ai/knowledge", dice::kb::normalizeSettings(dice::ai::mergeSettings(dice::kb::conf(cfg), J::parse(req->body()))));
                cfg.save();
            }
            jsonReply(ok(dice::kb::conf(cfg)), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 自定义条目：GET 列表；POST 新增/更新一条；DELETE ?id= 删除。
    app.registerHandler("/api/knowledge/entries", [](Req req, CB&& cb) {
        try {
            auto& kbase = dice::kb::KnowledgeBase::instance();
            if (req->method() == drogon::Post) {
                auto j = J::parse(req->body());
                auto e = dice::kb::entryFromJson(j.contains("entry") ? j["entry"] : j);
                if (e.title.empty() && e.content.empty()) { jsonReply(fail("empty entry"), std::move(cb)); return; }
                jsonReply(ok(dice::kb::entryToJson(kbase.upsert(e))), std::move(cb));
                return;
            }
            if (req->method() == drogon::Delete) {
                std::string id = req->getParameter("id");
                if (!kbase.remove(id)) { jsonReply(fail("not found"), std::move(cb)); return; }
                jsonReply(ok(nullptr), std::move(cb));
                return;
            }
            J arr = J::array();
            for (auto& e : kbase.entries()) arr.push_back(dice::kb::entryToJson(e));
            jsonReply(ok(J{{"entries", arr}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post, drogon::Delete});

    // 批量导入：{ entries: [ {title, content, tags, questions, direct} ] }，追加到现有条目。
    app.registerHandler("/api/knowledge/import", [](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::vector<dice::kb::Entry> add;
            if (j.contains("entries") && j["entries"].is_array())
                for (auto& e : j["entries"]) if (e.is_object()) add.push_back(dice::kb::entryFromJson(e));
            jsonReply(ok(J{{"imported", dice::kb::KnowledgeBase::instance().importEntries(add)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 检索测试：用当前设置（可临时覆盖）检索，返回命中、分数、FAQ 直答与将要注入的文字。
    app.registerHandler("/api/knowledge/search", [&cfg, &cmdRouter, &i18n](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string query = j.value("query", std::string());
            J settings = dice::kb::conf(cfg);
            if (j.contains("settings") && j["settings"].is_object()) settings = dice::kb::normalizeSettings(j["settings"]);
            auto opt = dice::kb::optionsFrom(settings);
            auto res = dice::kb::searchFor(cfg, cmdRouter, i18n.defaultLocale(), query, opt);
            auto hitJson = [](const dice::kb::Hit& h) {
                return J{{"source", h.source}, {"id", h.id}, {"title", h.title}, {"url", h.url},
                         {"text", dice::kb::truncateChars(h.text, 400)}, {"coverage", h.coverage},
                         {"score", h.score}, {"semantic", h.semantic}};
            };
            J hits = J::array(), below = J::array();
            for (auto& h : res.hits) hits.push_back(hitJson(h));
            for (auto& h : res.belowThreshold) below.push_back(hitJson(h));
            std::string injected = dice::kb::KnowledgeBase::buildContext(res.hits, opt.maxChars);
            J out{{"hits", hits}, {"below", below}, {"scanned", res.scanned}, {"elapsedMs", res.elapsedMs},
                  {"injected", injected}, {"injectedChars", dice::kb::charCount(injected)},
                  {"faqSimilarity", res.faqSimilarity}, {"faq", nullptr}};
            if (res.faq) out["faq"] = J{{"id", res.faq->id}, {"title", res.faq->title}, {"text", res.faq->text}};
            jsonReply(ok(out), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 状态：各来源条目数、是否可做语义检索。
    app.registerHandler("/api/knowledge/status", [&cfg, &cmdRouter, &i18n](Req, CB&& cb) {
        try {
            size_t helpN = 0;
            cmdRouter.visitHelp(i18n.defaultLocale(), "", [&](const CommandRouter::HelpEntryView&) { ++helpN; return true; });
            auto& kbase = dice::kb::KnowledgeBase::instance();
            jsonReply(ok(J{{"help", helpN}, {"docs", kbase.docCount()}, {"custom", kbase.entries().size()},
                           {"aiEnabled", dice::ai::enabled(cfg)}, {"embedModel", dice::ai::hasModel(cfg, "embed")}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // 是否把日志内图片落地到本地（data/logs/images），供网页导出内嵌。
    app.registerHandler("/api/system/save-log-images", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                cfg.set<bool>("dice/save_log_images", j.value("enabled", false));
                cfg.save();
            }
            jsonReply(ok(J{{"enabled", cfg.get<bool>("dice/save_log_images", false)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 回复中用户名包裹前后缀（dice.nick_prefix/nick_suffix，默认 <>，留空=不包裹）。
    app.registerHandler("/api/system/nick-wrap", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                cfg.set<std::string>("dice/nick_prefix", j.value("prefix", std::string("<")));
                cfg.set<std::string>("dice/nick_suffix", j.value("suffix", std::string(">")));
                cfg.save();
            }
            jsonReply(ok(J{{"prefix", cfg.get<std::string>("dice/nick_prefix", std::string("<"))},
                          {"suffix", cfg.get<std::string>("dice/nick_suffix", std::string(">"))}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 分段发送：dice/reply_segment_enabled（总开关，默认开）+
    // dice/reply_segment_len（阈值，默认600，夹[100,1000]）。
    app.registerHandler("/api/system/reply-segment", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                if (j.contains("enabled")) cfg.set<bool>("dice/reply_segment_enabled", j.value("enabled", true));
                if (j.contains("len")) {
                    int v = j.value("len", 600);
                    if (v < 100) v = 100; if (v > 1000) v = 1000;
                    cfg.set<int>("dice/reply_segment_len", v);
                }
                cfg.save();
            }
            jsonReply(ok(J{
                {"enabled", cfg.get<bool>("dice/reply_segment_enabled", true)},
                {"len", cfg.get<int>("dice/reply_segment_len", 600)}
            }), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 回复是否引用触发消息（dice.quote_reply，默认 true=引用投掷对象的发言）。
    app.registerHandler("/api/system/quote-reply", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                cfg.set<bool>("dice/quote_reply", j.value("enabled", true));
                cfg.save();
            }
            jsonReply(ok(J{{"enabled", cfg.get<bool>("dice/quote_reply", true)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 自动卡面：.st 改基础属性后落地衍生 HP/SAN/MP 并附摘要（dice.auto_card，默认 true）。
    app.registerHandler("/api/system/auto-card", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                cfg.set<bool>("dice/auto_card", j.value("enabled", true));
                cfg.save();
            }
            jsonReply(ok(J{{"enabled", cfg.get<bool>("dice/auto_card", true)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 默认自动同步玩家群名片；个人 .sn auto on/off 优先，保存后立即生效。
    app.registerHandler("/api/system/sn-auto", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                const auto j = J::parse(req->body());
                if (!j.is_object() || !j.contains("enabled") || !j["enabled"].is_boolean()) {
                    jsonReply(fail("enabled must be a boolean"), std::move(cb));
                    return;
                }
                const bool previous = cfg.get<bool>("dice/sn_auto", false);
                cfg.set<bool>("dice/sn_auto", j["enabled"].get<bool>());
                if (!cfg.save()) {
                    cfg.set<bool>("dice/sn_auto", previous);
                    jsonReply(fail("Failed to save settings"), std::move(cb));
                    return;
                }
            }
            jsonReply(ok(J{{"enabled", cfg.get<bool>("dice/sn_auto", false)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 禁用掷骰理由：.r 只显示结果，理由一律不显示（dice.roll_reason_disabled，默认 false）。
    app.registerHandler("/api/system/roll-reason", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                cfg.set<bool>("dice/roll_reason_disabled", j.value("disabled", false));
                cfg.save();
            }
            jsonReply(ok(J{{"disabled", cfg.get<bool>("dice/roll_reason_disabled", false)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ═══ Persona switching API ═══════════════════════════

    // List all personas
    app.registerHandler("/api/personas", [&personaMgr](Req, CB&& cb) {
        J arr = J::array();
        for (auto& t : personaMgr.listTemplates()) {
            arr.push_back(J{
                {"id", t.id}, {"name", t.name}, {"description", t.description},
                {"isBuiltin", t.isBuiltin}, {"entryCount", personaMgr.getEntryCount(t.id)},
                {"createdAt", t.createdAt}, {"updatedAt", t.updatedAt}
            });
        }
        jsonReply(ok(arr), std::move(cb));
    }, {drogon::Get});

    // Create a persona
    app.registerHandler("/api/personas", [&personaMgr](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string name = j.value("name", "");
            std::string desc = j.value("description", "");
            if (name.empty()) { jsonReply(fail("name is required"), std::move(cb)); return; }
            int id = personaMgr.createTemplate(name, desc);
            if (id < 0) { jsonReply(fail("name already exists or creation failed"), std::move(cb)); return; }
            jsonReply(ok(J{{"id", id}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Import a persona (specific route — before {1} to avoid path-param conflict)
    app.registerHandler("/api/personas/import", [&personaMgr](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            int id = personaMgr.importTemplate(j);
            if (id < 0) { jsonReply(fail("import failed (name may exist)"), std::move(cb)); return; }
            jsonReply(ok(J{{"id", id}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Weighted global activation (specific routes must precede {1}).
    app.registerHandler("/api/personas/pool", [&personaMgr](Req, CB&& cb) {
        jsonReply(ok(personaMgr.getPersonaPool()), std::move(cb));
    }, {drogon::Get});
    app.registerHandler("/api/personas/pool", [&personaMgr](Req req, CB&& cb) {
        try {
            const auto body = J::parse(req->body());
            if (!personaMgr.setPersonaPool(body.at("pool")))
                throw std::invalid_argument("Invalid persona pool or failed to save");
            jsonReply(ok(personaMgr.getPersonaPool()), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put});

    // Get active persona info (specific route — before {1})
    app.registerHandler("/api/personas/active", [&personaMgr, &cfg](Req req, CB&& cb) {
        std::string groupId = req->getParameter("groupId");
        std::string platform = req->getParameter("platform");
        std::string adapterId = req->getParameter("adapterId");
        const bool hasGroupOverride =
            !groupId.empty() && personaMgr.hasGroupPersonaOverride(groupId, platform);
        int activeId = personaMgr.getActivePersona(groupId, platform);
        const auto adapterDefault = personaMgr.adapterDefaultPersona(adapterId);
        if (!hasGroupOverride && adapterDefault) activeId = *adapterDefault;
        J data;
        data["activeId"] = activeId;
        if (activeId > 0) {
            auto t = personaMgr.getTemplateById(activeId);
            if (t.id > 0) {
                data["name"] = t.name;
                data["description"] = t.description;
            }
        }
        data["globalId"] = cfg.get<int>("persona/global", 0);
        data["pool"] = personaMgr.getPersonaPool();
        data["adapterDefaultId"] = adapterDefault ? J(*adapterDefault) : J(nullptr);
        data["hasGroupOverride"] = hasGroupOverride;
        data["inheritsGlobal"] = !groupId.empty() && !hasGroupOverride;
        jsonReply(ok(data), std::move(cb));
    }, {drogon::Get});

    // Clear a group/channel override so it inherits the global persona.
    // Empty groupId is rejected deliberately: this endpoint must never reset
    // the process-wide selection by accident.
    app.registerHandler("/api/personas/active", [&personaMgr, &cfg](Req req, CB&& cb) {
        std::string groupId = req->getParameter("groupId");
        std::string platform = req->getParameter("platform");
        std::string adapterId = req->getParameter("adapterId");
        if (groupId.empty()) {
            jsonReply(fail("groupId is required"), std::move(cb));
            return;
        }
        if (!personaMgr.clearGroupPersona(groupId, platform)) {
            jsonReply(fail("failed to clear group persona override"), std::move(cb));
            return;
        }
        const auto adapterDefault = personaMgr.adapterDefaultPersona(adapterId);
        jsonReply(ok(J{
            {"activeId", adapterDefault ? *adapterDefault : personaMgr.getActivePersona(groupId, platform)},
            {"globalId", cfg.get<int>("persona/global", 0)},
            {"adapterDefaultId", adapterDefault ? J(*adapterDefault) : J(nullptr)},
            {"hasGroupOverride", false},
            {"inheritsGlobal", true}
        }), std::move(cb));
    }, {drogon::Delete});

    // Get persona detail
    app.registerHandler("/api/personas/{1}", [&personaMgr](Req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            auto t = personaMgr.getTemplateById(id);
            if (t.id <= 0) { jsonReply(fail("persona not found"), std::move(cb)); return; }
            jsonReply(ok(J{
                {"id", t.id}, {"name", t.name}, {"description", t.description},
                {"isBuiltin", t.isBuiltin}, {"entryCount", personaMgr.getEntryCount(id)},
                {"createdAt", t.createdAt}, {"updatedAt", t.updatedAt}
            }), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // Update persona metadata
    app.registerHandler("/api/personas/{1}", [&personaMgr](Req req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            auto j = J::parse(req->body());
            std::string name = j.value("name", "");
            std::string desc = j.value("description", "");
            if (!personaMgr.updateTemplateMeta(id, name, desc)) {
                jsonReply(fail("update failed (name may already exist)"), std::move(cb)); return;
            }
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put});

    // Delete a persona
    app.registerHandler("/api/personas/{1}", [&personaMgr](Req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            if (!personaMgr.deleteTemplate(id)) {
                jsonReply(fail("cannot delete (built-in or not found)"), std::move(cb)); return;
            }
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Delete});

    // Copy a persona
    app.registerHandler("/api/personas/{1}/copy", [&personaMgr](Req req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            auto j = J::parse(req->body());
            std::string newName = j.value("newName", "");
            if (newName.empty()) { jsonReply(fail("newName is required"), std::move(cb)); return; }
            int newId = personaMgr.copyTemplate(id, newName);
            if (newId < 0) { jsonReply(fail("copy failed (source not found or name exists)"), std::move(cb)); return; }
            jsonReply(ok(J{{"id", newId}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Activate a persona (set as current)
    app.registerHandler("/api/personas/{1}/activate", [&personaMgr](Req req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            auto j = J::parse(req->body());
            std::string groupId = j.value("groupId", "");
            std::string platform = j.value("platform", "onebot_v11");
            if (!personaMgr.setActivePersona(id, groupId, platform)) {
                jsonReply(fail("failed to activate persona"), std::move(cb));
                return;
            }
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // List persona entries
    app.registerHandler("/api/personas/{1}/entries", [&personaMgr](Req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            J arr = J::array();
            for (auto& e : personaMgr.listEntries(id)) {
                arr.push_back(J{
                    {"id", e.id}, {"personaId", e.personaId},
                    {"locale", e.locale}, {"key", e.key}, {"value", e.value}, {"format", e.format}
                });
            }
            jsonReply(ok(arr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // Set/update a persona entry (upsert)
    app.registerHandler("/api/personas/{1}/entries", [&personaMgr](Req req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            auto j = J::parse(req->body());
            std::string locale = j.value("locale", "zh-Hans");
            std::string key = j.value("key", "");
            std::string value = weighted_templates::apiValue(j);
            std::string format = j.value("format", "plain");
            if (key.empty()) { jsonReply(fail("key is required"), std::move(cb)); return; }
            if (!personaMgr.setEntry(id, locale, key, value, format)) {
                jsonReply(fail("failed to set entry"), std::move(cb)); return;
            }
            // Hot-reload into I18n if this persona is currently active
            personaMgr.loadIntoI18n(id);
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put});

    // Delete a persona entry
    app.registerHandler("/api/personas/{1}/entries", [&personaMgr](Req req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            // For DELETE, pass locale and key as query params or body
            auto j = J::parse(req->body());
            std::string locale = j.value("locale", "zh-Hans");
            std::string key = j.value("key", "");
            if (key.empty()) { jsonReply(fail("key is required"), std::move(cb)); return; }
            if (!personaMgr.deleteEntry(id, locale, key)) {
                jsonReply(fail("failed to delete entry"), std::move(cb)); return;
            }
            personaMgr.loadIntoI18n(id);
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Delete});

    // Export a persona
    app.registerHandler("/api/personas/{1}/export", [&personaMgr](Req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            auto data = personaMgr.exportTemplate(id);
            if (data.is_null()) { jsonReply(fail("persona not found"), std::move(cb)); return; }
            jsonReply(ok(data), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // #6 合并转发：回复字符数超过阈值(默认1200，应用于所有回复)时强制以聊天记录形式发送
    //（dice.forward_long 开关 + dice.forward_threshold 阈值）。
    app.registerHandler("/api/system/forward-long", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                cfg.set<bool>("dice/forward_long", j.value("enabled", false));
                if (j.contains("threshold") && j["threshold"].is_number()) {
                    int th = j["threshold"].get<int>();
                    if (th < 1) th = 1;
                    cfg.set<int>("dice/forward_threshold", th);
                }
                cfg.save();
            }
            jsonReply(ok(J{{"enabled", cfg.get<bool>("dice/forward_long", false)},
                          {"threshold", cfg.get<int>("dice/forward_threshold", 1200)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 图床配置（mode qq/none/generic/local + url/file_field/headers/result_path/public_base）。
    app.registerHandler("/api/system/image-host", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                cfg.set<J>("dice/image_host", j);
                cfg.save();
            }
            J cur = cfg.get<J>("dice/image_host", J::object());
            if (!cur.is_object()) cur = J::object();
            if (!cur.contains("mode")) cur["mode"] = "qq";
            jsonReply(ok(cur), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 图片发送方式（base64 内嵌 / httpurl + 可配 host，默认 localhost:<端口>）。
    app.registerHandler("/api/system/image-send", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                std::string mode = j.value("mode", std::string("base64"));
                if (mode != "base64" && mode != "httpurl") mode = "base64";
                cfg.set<J>("dice/image_send", J{{"mode", mode}, {"host", j.value("host", std::string())}});
                cfg.save();
            }
            J cur = cfg.get<J>("dice/image_send", J::object());
            if (!cur.is_object()) cur = J::object();
            if (!cur.contains("mode") || !cur["mode"].is_string()) cur["mode"] = "base64";
            if (!cur.contains("host") || !cur["host"].is_string()) cur["host"] = "";
            // 前端占位提示用的默认 host。
            cur["default_host"] = "localhost:" + std::to_string(cfg.get<int>("server/port", 18088));
            jsonReply(ok(cur), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 出站消息表现形式。三档方案共享数据与人格，适配器只负责按能力
    // 渲染 Markdown / 原生富回复，无法使用富消息的平台安全回退为文字。
    // 兼容旧前端接口。实际配置统一写入作用域配置树，避免把运行策略
    // 混入适配器连接凭据。
    app.registerHandler("/api/system/message-format", [&cfg, st, &adapterMgr](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                std::string mode = j.value("mode", std::string("traditional"));
                if (mode == "card") mode = "standard";
                if (mode != "standard" && mode != "visual") mode = "traditional";
                cfg.set<std::string>("dice/message_format", mode);
                if (j.contains("adapters") && j["adapters"].is_array()) {
                    for (auto& e : j["adapters"]) {
                        if (!e.is_object()) continue;
                        const std::string id = e.value("id", std::string());
                        std::string am = e.value("mode", std::string());
                        if (am == "card") am = "standard";
                        if (am != "standard" && am != "visual" && am != "traditional") am = "";
                        int aid = 0; try { aid = std::stoi(id); } catch (...) { continue; }
                        try { (void)st->get<AdapterRow>(aid); } catch (...) { continue; }
                        const J values = am.empty() ? J::object() : J{{"message_format", am}};
                        const J clear = am.empty() ? J::array({"message_format"}) : J::array();
                        scoped_settings::setSection(cfg, "account", id, "dice", values, clear);
                    }
                }
                cfg.save();
                IAdapter::setPresentationStyle(presentationStyleFromString(mode));
                for (const auto& row : st->get_all<AdapterRow>())
                    applyScopedAdapterSettings(adapterMgr.getAdapter(std::to_string(row.id)), cfg);
            }
            const std::string rawMode = cfg.get<std::string>("dice/message_format", "traditional");
            const std::string mode = presentationStyleName(presentationStyleFromString(rawMode));
            J adapters = J::array();
            for (auto& r : st->get_all<AdapterRow>()) {
                const J cfg2 = scoped_settings::rawSection(
                    cfg.getAll(), "account", std::to_string(r.id), "dice");
                adapters.push_back(J{{"id", std::to_string(r.id)}, {"type", r.type == static_cast<int>(AdapterType::kUnknown) ? "onebot_v11" : adapterTypeToString(static_cast<AdapterType>(r.type))},
                                     {"name", r.name},
                                     {"loginId", [&] { auto a = adapterMgr.getAdapter(std::to_string(r.id)); return a ? a->getLoginId() : std::string(); }()},
                                     {"loginName", [&] { auto a = adapterMgr.getAdapter(std::to_string(r.id)); return a ? a->getLoginName() : std::string(); }()},
                                     {"appId", [&] { auto a = adapterMgr.getAdapter(std::to_string(r.id)); if (auto off = std::dynamic_pointer_cast<QQOfficialAdapter>(a)) return off->appId(); return std::string(); }()},
                                     {"mode", cfg2.value("message_format", std::string())}});
            }
            jsonReply(ok(J{{"mode", mode}, {"adapters", adapters}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // Masters (bot owners), stored in config dice.masters.
    // 条目 {platform, adapter_id, id}：adapter_id 为空 = 该平台全部账号；
    // platform 为空 = 旧版任意平台。dice/master_inherit 控制跨平台绑定身份继承骰主。
    app.registerHandler("/api/masters", [&cfg, st](Req req, CB&& cb) {
        try {
            J arr = cfg.get<J>("dice/masters", J::array());
            if (!arr.is_array()) arr = J::array();
            const bool masterInherit = cfg.get<bool>("dice/master_inherit", true);
            // 玩家昵称（用于前端显示“昵称(id)”）；QQ 官方机器人的 OpenID 先映射到公共号再查。
            auto nickOf = [&](const std::string& plat, const std::string& id) -> std::string {
                std::string uid = id;
                if (plat == "qq_official") {
                    try {
                        auto eps = st->get_all<IdentityEndpointRow>(orm::where(
                            orm::c(&IdentityEndpointRow::adapterType) == std::string("qq_official") and
                            orm::c(&IdentityEndpointRow::kind) == std::string("user") and
                            orm::c(&IdentityEndpointRow::endpointId) == id));
                        if (!eps.empty()) {
                            auto ent = st->get<IdentityRow>(eps.front().identityId);
                            uid = ent.publicId;
                        }
                    } catch (...) {}
                }
                try {
                    auto rows = st->get_all<PlayerProfileRow>(orm::where(
                        orm::c(&PlayerProfileRow::platform) == plat and
                        orm::c(&PlayerProfileRow::userId) == uid), orm::limit(1));
                    if (!rows.empty()) return rows.front().nickname;
                } catch (...) {}
                return {};
            };
            // Normalize legacy bare-string entries to {platform:"", adapter_id:"", id}.
            J norm = J::array();
            for (auto& m : arr) {
                std::string plat, adapter, id;
                if (m.is_string()) id = m.get<std::string>();
                else if (m.is_object()) { plat = m.value("platform", ""); adapter = m.value("adapter_id", m.value("adapterId", "")); id = m.value("id", ""); }
                if (id.empty()) continue;
                norm.push_back(J{{"platform", plat}, {"adapter_id", adapter}, {"id", id}, {"nickname", nickOf(plat, id)}});
            }
            if (req->method() == drogon::Post) {
                auto j = J::parse(req->body(), nullptr, false);
                if (!j.is_object()) { jsonReply(fail("invalid JSON request"), std::move(cb)); return; }
                std::string plat = j.value("platform", "onebot_v11");
                std::string adapter = j.value("adapter_id", j.value("adapterId", std::string()));
                std::string id = j.value("id", "");
                const bool hasInherit = j.contains("master_inherit") && j["master_inherit"].is_boolean();
                if (id.empty() && !hasInherit) { jsonReply(fail("id required"), std::move(cb)); return; }
                if (!id.empty()) {
                    // OpenID 按 AppID 独立：官方机器人的骰主必须落到具体账号，不接受平台级。
                    if (plat == "qq_official" && adapter.empty()) {
                        jsonReply(fail("QQ 官方机器人的 OpenID 按 AppID 独立，必须指定具体适配器账号"), std::move(cb)); return;
                    }
                    bool exists = false;
                    for (auto& m : norm)
                        if (m.value("platform", "") == plat && m.value("adapter_id", "") == adapter && m.value("id", "") == id) exists = true;
                    if (!exists) norm.push_back(J{{"platform", plat}, {"adapter_id", adapter}, {"id", id}});
                    cfg.set<J>("dice/masters", norm); cfg.save();
                }
                // 跨平台骰主继承开关随本接口一并保存。
                if (hasInherit) {
                    cfg.set<bool>("dice/master_inherit", j["master_inherit"].get<bool>()); cfg.save();
                }
            }
            jsonReply(ok(J{{"items", norm}, {"master_inherit", masterInherit}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});

    // B：骰主通知设置（dice/notice）。GET 读（附事件目录 catalog 供前端分组勾选），
    // PUT 覆盖 windows（含逐项 events + 显示名 name）+ webhook + smtp。
    registerNoticeRuleRoutes(db,cfg,adapterMgr);
    app.registerHandler("/api/system/notice", [&cfg](Req req, CB&& cb) {
        try {
            std::lock_guard lock(notice_rules::configMutex());
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                J out = dice::notice::conf(cfg);
                J wins = J::array();
                if (j.contains("windows") && j["windows"].is_array())
                    for (auto& w : j["windows"]) {
                        if (!w.is_object()) continue;
                        std::string cid = w.value("chat_id", std::string());
                        if (cid.empty()) continue;
                        int mask = w.value("level_mask", (int)dice::notice::kAll);
                        if (mask < 0) mask = 0; if (mask > (int)dice::notice::kAll) mask = dice::notice::kAll;
                        J evs = J::array();
                        if (w.contains("events") && w["events"].is_array())
                            for (auto& e : w["events"]) if (e.is_string() && dice::notice::areaOf(e.get<std::string>())) evs.push_back(e);
                        wins.push_back(J{{"platform", w.value("platform", std::string())},
                                         {"adapter_id", w.value("adapter_id", std::string())}, {"chat_id", cid},
                                         {"is_group", w.value("is_group", true)}, {"name", w.value("name", std::string())},
                                         {"level_mask", mask}, {"events", evs},
                                         {"subscription",w.value("subscription",evs.empty()?std::string("levels"):std::string("events"))}});
                    }
                if(j.contains("windows"))out["windows"] = wins;
                // Webhook（POST JSON 到第三方）。
                J wh = (j.contains("webhook") && j["webhook"].is_object()) ? j["webhook"] : J::object();
                int whm = wh.value("level_mask", (int)dice::notice::kAll);
                if (whm < 1) whm = 1; if (whm > (int)dice::notice::kAll) whm = dice::notice::kAll;
                out["webhook"] = J{{"enabled", wh.value("enabled", false)},
                                   {"url", wh.value("url", std::string())}, {"level_mask", whm}};
                // SMTP 邮件。
                J sm = (j.contains("smtp") && j["smtp"].is_object()) ? j["smtp"] : J::object();
                int smm = sm.value("level_mask", (int)dice::notice::kAll);
                if (smm < 1) smm = 1; if (smm > (int)dice::notice::kAll) smm = dice::notice::kAll;
                int smport = sm.value("port", 465); if (smport < 1 || smport > 65535) smport = 465;
                out["smtp"] = J{{"enabled", sm.value("enabled", false)},
                                {"host", sm.value("host", std::string())}, {"port", (long long)smport},
                                {"ssl", sm.value("ssl", true)},
                                {"user", sm.value("user", std::string())}, {"pass", sm.value("pass", std::string())},
                                {"from", sm.value("from", std::string())}, {"to", sm.value("to", std::string())},
                                {"level_mask", smm}};
                cfg.set<J>("dice/notice", out); cfg.save();
            }
            J nc = cfg.get<J>("dice/notice", J::object());
            if (!nc.is_object()) nc = J::object();
            if (!nc.contains("windows") || !nc["windows"].is_array()) nc["windows"] = J::array();
            if (!nc.contains("webhook") || !nc["webhook"].is_object())
                nc["webhook"] = J{{"enabled", false}, {"url", std::string()}, {"level_mask", (int)dice::notice::kAll}};
            if (!nc.contains("smtp") || !nc["smtp"].is_object())
                nc["smtp"] = J{{"enabled", false}, {"host", std::string()}, {"port", 465}, {"ssl", true},
                               {"user", std::string()}, {"pass", std::string()},
                               {"from", std::string()}, {"to", std::string()}, {"level_mask", (int)dice::notice::kAll}};
            // 事件目录（op → 区域），前端据此渲染分区逐项勾选。
            J cat = J::array();
            for (auto& [op, area] : dice::notice::eventCatalog()) cat.push_back(J{{"op", op}, {"area", area}, {"default", !dice::notice_rules::optInOnly(op)}});
            nc["catalog"] = cat;
            jsonReply(ok(nc), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // B：发送测试通知（走完整 notify 链路：窗口 + Webhook + SMTP + 审计）。
    app.registerHandler("/api/system/notice/test", [&cfg, &adapterMgr](Req req, CB&& cb) {
        try {
            const auto body=req->body().empty()?J::object():J::parse(req->body());
            const auto id=body.value("id",std::string());
            if(!id.empty()) {const auto rules=notice_rules::all(dice::notice::conf(cfg));
                if(std::none_of(rules.begin(),rules.end(),[&](const auto& r){return r.value("id",std::string())==id;}))throw std::invalid_argument("通知规则不存在");}
            dice::notice::notify(cfg, adapterMgr, dice::notice::kImportant,
                "\xe8\xbf\x99\xe6\x98\xaf\xe4\xb8\x80\xe6\x9d\xa1\xe6\xb5\x8b\xe8\xaf\x95\xe9\x80\x9a\xe7\x9f\xa5\xe3\x80\x82", "", "", "test", "", id);
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // B：审计日志查看（data/audit/notice_*.jsonl，倒序取最近 N 条）。
    app.registerHandler("/api/system/audit", [](Req, CB&& cb) {
        try {
            namespace fs = std::filesystem;
            J arr = J::array();
            fs::path dir = "data/audit";
            std::vector<fs::path> files;
            if (fs::exists(dir)) for (auto& e : fs::directory_iterator(dir))
                if (e.is_regular_file() && e.path().extension() == ".jsonl") files.push_back(e.path());
            std::sort(files.begin(), files.end());
            const int limit = 200;
            std::vector<std::string> lines;
            for (auto it = files.rbegin(); it != files.rend() && (int)lines.size() < limit; ++it) {
                std::ifstream f(*it); std::string ln; std::vector<std::string> fl;
                while (std::getline(f, ln)) if (!ln.empty()) fl.push_back(ln);
                for (auto rit = fl.rbegin(); rit != fl.rend() && (int)lines.size() < limit; ++rit) lines.push_back(*rit);
            }
            for (auto& ln : lines) { try { arr.push_back(J::parse(ln)); } catch (...) {} }
            jsonReply(ok(J{{"items", arr}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // 删除骰主：新三段式 /api/masters/{平台}/{适配器账号}/{ID}（"_" = 空）。
    app.registerHandler("/api/masters/{1}/{2}/{3}", [&cfg](Req, CB&& cb, const std::string& platRaw, const std::string& adapterRaw, const std::string& id) {
        try {
            std::string plat = (platRaw == "_") ? "" : platRaw;   // "_" = legacy empty platform
            std::string adapter = (adapterRaw == "_") ? "" : adapterRaw;
            J arr = cfg.get<J>("dice/masters", J::array());
            J keep = J::array();
            for (auto& m : arr) {
                std::string p = m.is_string() ? std::string("") : m.value("platform", "");
                std::string a = m.is_string() ? std::string("") : m.value("adapter_id", m.value("adapterId", ""));
                std::string i = m.is_string() ? m.get<std::string>() : m.value("id", "");
                if (p == plat && a == adapter && i == id) continue;   // drop the matched one
                keep.push_back(J{{"platform", p}, {"adapter_id", a}, {"id", i}});
            }
            cfg.set<J>("dice/masters", keep); cfg.save();
            jsonReply(ok(keep), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Delete});

    // 兼容旧版二段式删除（adapter 视为空）。
    app.registerHandler("/api/masters/{1}/{2}", [&cfg](Req, CB&& cb, const std::string& platRaw, const std::string& id) {
        try {
            std::string plat = (platRaw == "_") ? "" : platRaw;
            J arr = cfg.get<J>("dice/masters", J::array());
            J keep = J::array();
            for (auto& m : arr) {
                std::string p = m.is_string() ? std::string("") : m.value("platform", "");
                std::string i = m.is_string() ? m.get<std::string>() : m.value("id", "");
                if (p == plat && i == id) continue;
                keep.push_back(J{{"platform", p}, {"id", i}});
            }
            cfg.set<J>("dice/masters", keep); cfg.save();
            jsonReply(ok(keep), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Delete});

    // Triggered announcement broadcast (set/cancel/status).
    app.registerHandler("/api/broadcast", [&adapterMgr](Req req, CB&& cb) {
        try {
            auto& bm = BroadcastManager::instance();
            if (req->method() == drogon::Post) {
                auto j = J::parse(req->body(), nullptr, false);
                if (!j.is_object()) { jsonReply(fail("invalid JSON request"), std::move(cb)); return; }
                std::string c = j.value("content", "");
                // Truncate to 200 Unicode code points (UTF-8 aware).
                int cps = 0; size_t cut = c.size();
                for (size_t i = 0; i < c.size();) {
                    unsigned char ch = c[i];
                    i += ch < 0x80 ? 1 : ch < 0xE0 ? 2 : ch < 0xF0 ? 3 : 4;
                    if (++cps == 200) { cut = i; break; }
                }
                if (cut < c.size()) c = c.substr(0, cut);
                if (c.empty()) { jsonReply(fail("empty"), std::move(cb)); return; }
                bm.set(c);
            } else if (req->method() == drogon::Delete) {
                bm.cancel();
            }
            int total = 0;
            for (auto& a : adapterMgr.allAdapters())
                if (a->isConnected()) total += (int)a->getGroupList().size();
            jsonReply(ok(J{{"active", bm.active()}, {"content", bm.content()},
                          {"pushed", bm.pushedCount()}, {"total", total}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post, drogon::Delete});

    // Command reference catalog, rendered for one locale (?lang=zh-Hant|zh-Hans|en).
    // Merges docs/commands.json with i18n descriptions + editable reply templates.
    app.registerHandler("/api/commands", [st, &i18n](Req req, CB&& cb) {
        try {
            std::string lang = "zh-Hans";
            auto& q = req->getParameters();
            if (auto it = q.find("lang"); it != q.end() && !it->second.empty()) lang = it->second;
            Locale loc = localeFromString(lang);

            J cat;
            { std::ifstream f("docs/commands.json"); if (!f) f.open("../docs/commands.json");
              if (f) f >> cat; }
            if (!cat.is_array()) cat = J::array();

            // overrides for this locale, from DB
            std::map<std::string, std::string> ov;
            std::map<std::string, std::string> ovFormat;
            if (st) for (auto& r : st->get_all<I18nOverrideRow>())
                if (r.locale == lang) { ov[r.key] = r.value; ovFormat[r.key] = r.format; }

            // Derive the {placeholder} variables a template uses + their descriptions.
            auto deriveVars = [&i18n, loc](const std::string& tmpl) -> J {
                J vars = J::array();
                std::set<std::string> seen;
                for (size_t i = 0; i < tmpl.size();) {
                    if (tmpl[i] == '{') {
                        size_t e = tmpl.find('}', i + 1);
                        if (e == std::string::npos) break;
                        std::string name = tmpl.substr(i + 1, e - i - 1);
                        if (!name.empty() && seen.insert(name).second) {
                            std::string descKey = "tplvar." + name;
                            std::string desc = i18n.tr(loc, descKey);
                            if (desc == descKey) desc = "";   // no description registered
                            vars.push_back(J{{"name", name}, {"desc", desc}});
                        }
                        i = e + 1;
                    } else ++i;
                }
                return vars;
            };

            J out = J::array();
            const auto allDefaults = i18n.flatten(loc);
            for (auto& c : cat) {
                std::string descKey = c.value("descKey", "");
                J row;
                row["cmd"] = c.value("cmd", "");
                std::string title;
                if (c.contains("title")) {
                    if (c["title"].is_object()) title = c["title"].value(lang, c["title"].value("zh-Hans", std::string()));
                    else if (c["title"].is_string()) title = c["title"].get<std::string>();
                }
                row["title"] = title;
                row["category"] = c.value("category", "通用");
                row["sources"] = c.value("sources", J::array());
                row["example"] = c.value("example", "");
                std::string desc;
                if (c.contains("desc")) {
                    if (c["desc"].is_object())
                        desc = c["desc"].value(lang, c["desc"].value("zh-Hans", std::string()));
                    else if (c["desc"].is_string()) desc = c["desc"].get<std::string>();
                }
                if (desc.empty() && !descKey.empty()) desc = i18n.tr(loc, descKey);
                row["desc"] = desc;
                J replies = J::array();
                std::set<std::string> replyKeys;
                auto appendReply = [&](const std::string& key, const std::string& example = std::string()) {
                    if (!replyKeys.insert(key).second) return;
                    const auto presets = i18n.defaultTemplates(loc, key);
                    const std::string presetStyle = presentationStyleName(IAdapter::presentationStyle());
                    std::string def = presets[presetStyle]["value"].get<std::string>();
                    replies.push_back(J{
                        {"key", key},
                        {"default", def},
                        {"override", ov.count(key) ? J(ov[key]) : J(nullptr)},
                        {"format", ov.count(key) ? ovFormat[key] : "plain"},
                        {"defaultFormat", presets[presetStyle]["format"]},
                        {"presets", presets}, {"presetStyle", presetStyle},
                        {"v2key", legacyv2::v2KeyFor(key)},
                        {"example", example},
                        {"vars", deriveVars(def)}
                    });
                    replies.back().update(outcomeTextMetadata(i18n, loc, key));
                };
                if (c.contains("replyKeys") && c["replyKeys"].is_array()) {
                    bool hasRex = c.contains("replyExamples") && c["replyExamples"].is_object();
                    for (auto& rk : c["replyKeys"]) {
                        std::string key = rk.get<std::string>();
                        std::string ex = hasRex ? c["replyExamples"].value(key, std::string()) : std::string();
                        appendReply(key, ex);
                    }
                }
                // Large command families (for example .game/.npc/.send) regularly
                // gain new reply keys. Prefix expansion keeps their WebUI category
                // complete without requiring every locale key to be duplicated here.
                if (c.contains("replyPrefixes") && c["replyPrefixes"].is_array()) {
                    for (auto& rp : c["replyPrefixes"]) {
                        if (!rp.is_string()) continue;
                        const std::string prefix = rp.get<std::string>();
                        for (const auto& [key, _] : allDefaults)
                            if (key.compare(0, prefix.size(), prefix) == 0) appendReply(key);
                    }
                }
                row["replies"] = replies;
                out.push_back(row);
            }
            jsonReply(ok(out), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // Editable reply templates: set (PUT) / reset (DELETE) an override.
    app.registerHandler("/api/templates", [st, &i18n](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string lang = j.value("locale", "");
            std::string key = j.value("key", "");
            std::string value = weighted_templates::apiValue(j);
            std::string format = j.value("format", "plain") == "markdown" ? "markdown" : "plain";
            if (lang.empty() || key.empty()) { jsonReply(fail("locale & key required"), std::move(cb)); return; }
            // upsert DB
            auto rows = st->get_all<I18nOverrideRow>(
                orm::where(orm::c(&I18nOverrideRow::locale) == lang and orm::c(&I18nOverrideRow::key) == key));
            if (rows.empty()) { I18nOverrideRow r; r.locale = lang; r.key = key; r.value = value; r.format = format; st->insert(r); }
            else { auto r = rows.front(); r.value = value; r.format = format; st->update(r); }
            i18n.setOverride(localeFromString(lang), key, value, contentFormatFromString(format));
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put});

    app.registerHandler("/api/templates/{1}/{2}", [st, &i18n](Req, CB&& cb, const std::string& lang, const std::string& key) {
        try {
            st->remove_all<I18nOverrideRow>(
                orm::where(orm::c(&I18nOverrideRow::locale) == lang and orm::c(&I18nOverrideRow::key) == key));
            i18n.clearOverride(localeFromString(lang), key);
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Delete});

    // Export all custom reply overrides with explicit format metadata.
    app.registerHandler("/api/templates/export", [st](Req, CB&& cb) {
        try {
            J out = J::object();
            if (st) for (auto& r : st->get_all<I18nOverrideRow>())
                out[r.locale][r.key] = weighted_templates::apiRecord(r.value, r.format);
            jsonReply(ok(out), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // Import custom reply overrides. Body: { data: { locale: { key: value } } }
    // (or the bare { locale: {...} } object). Upserts each and applies live.
    app.registerHandler("/api/templates/import", [st, &i18n](Req req, CB&& cb) {
        try {
            J body = J::parse(req->body());
            J data = body.contains("data") ? body["data"] : body;
            if (!data.is_object()) { jsonReply(fail("invalid json"), std::move(cb)); return; }
            // Validate the entire document before applying any entry.
            for (auto& [lang, keys] : data.items()) {
                if (!keys.is_object()) continue;
                for (auto& [key, val] : keys.items()) {
                    if (val.is_string()) weighted_templates::decode(val.get<std::string>());
                    else if (val.is_object()) weighted_templates::apiValue(val);
                }
            }
            int n = 0;
            for (auto& [lang, keys] : data.items()) {
                if (!keys.is_object()) continue;
                for (auto& [key, val] : keys.items()) {
                    std::string value, format = "plain";
                    if (val.is_string()) value = val.get<std::string>();
                    else if (val.is_object()) {
                        value = weighted_templates::apiValue(val);
                        format = val.value("format", "plain") == "markdown" ? "markdown" : "plain";
                    } else continue;
                    auto rows = st->get_all<I18nOverrideRow>(
                        orm::where(orm::c(&I18nOverrideRow::locale) == lang and orm::c(&I18nOverrideRow::key) == key));
                    if (rows.empty()) { I18nOverrideRow r; r.locale = lang; r.key = key; r.value = value; r.format = format; st->insert(r); }
                    else { auto r = rows.front(); r.value = value; r.format = format; st->update(r); }
                    i18n.setOverride(localeFromString(lang), key, value, contentFormatFromString(format));
                    ++n;
                }
            }
            jsonReply(ok(J{{"imported", n}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Plain → Markdown with the same visible text: literal Markdown characters
    // outside template syntax are escaped. Converts only; the editor saves.
    app.registerHandler("/api/templates/markdown-source", [](Req req, CB&& cb) {
        try {
            const auto value = weighted_templates::apiValue(J::parse(req->body()));
            jsonReply(ok(J{{"value", template_markdown::convert(value)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Convert every plain override (global, or one persona) to Markdown in one
    // go, e.g. after migrating old Dice! texts. {personaId?, locale?, dryRun?}.
    // Returns how many entries are plain and how many need escapes.
    app.registerHandler("/api/templates/convert-markdown", [st, &i18n, &personaMgr](Req req, CB&& cb) {
        try {
            const auto j = J::parse(req->body().empty() ? std::string("{}") : std::string(req->body()));
            const int personaId = j.value("personaId", 0);
            const std::string locale = j.value("locale", std::string());
            const bool dryRun = j.value("dryRun", false);
            int total = 0, changed = 0;
            auto visit = [&](const std::string& value, const std::string& format, const std::string& entryLocale) {
                if (format == "markdown" || (!locale.empty() && entryLocale != locale)) return std::optional<std::string>();
                auto converted = template_markdown::convert(value);
                ++total; if (converted != value) ++changed;
                return std::optional<std::string>(std::move(converted));
            };
            if (personaId > 0) {
                for (const auto& entry : personaMgr.listEntries(personaId)) {
                    const auto converted = visit(entry.value, entry.format, entry.locale);
                    if (converted && !dryRun && !personaMgr.setEntry(personaId, entry.locale, entry.key, *converted, "markdown"))
                        throw std::runtime_error("failed to update persona entry " + entry.key);
                }
                if (!dryRun && total) personaMgr.loadIntoI18n(personaId);
            } else if (st) {
                for (auto row : st->get_all<I18nOverrideRow>()) {
                    const auto converted = visit(row.value, row.format, row.locale);
                    if (!converted || dryRun) continue;
                    row.value = *converted; row.format = "markdown"; st->update(row);
                    i18n.setOverride(localeFromString(row.locale), row.key, row.value, ContentFormat::kMarkdown);
                }
            }
            jsonReply(ok(J{{"total", total}, {"escaped", changed}, {"converted", dryRun ? 0 : total}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Text/card serialization preview only; no real messages or credentials.
    app.registerHandler("/api/templates/preview", [&i18n](Req req, CB&& cb) {
        try {
            jsonReply(ok(outbound::templatePreview(J::parse(req->body()), &i18n)), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 已加载语言列表（内置 + i18n/ 目录的自定义翻译文件），供
    // 群语言下拉 / 指令列表语言切换等动态展示。[{code, name}]
    app.registerHandler("/api/i18n/locales", [&i18n](Req, CB&& cb) {
        J arr = J::array();
        for (auto& [code, name] : i18n.listLocales())
            arr.push_back(J{{"code", code}, {"name", name}});
        jsonReply(ok(arr), std::move(cb));
    }, {drogon::Get});

    // ALL editable text: every i18n string key for a locale (default + override),
    // grouped by top-level namespace. Powers the "全部文本" customization view.
    app.registerHandler("/api/i18n/all", [st, &i18n](Req req, CB&& cb) {
        try {
            std::string lang = "zh-Hans";
            if (auto it = req->getParameter("lang"); !it.empty()) lang = it;
            Locale loc = localeFromString(lang);
            auto defaults = i18n.flatten(loc);
            // overrides for this locale from DB
            std::map<std::string, std::string> ov;
            std::map<std::string, std::string> ovFormat;
            if (st) for (auto& r : st->get_all<I18nOverrideRow>())
                if (r.locale == lang) { ov[r.key] = r.value; ovFormat[r.key] = r.format; }
            J arr = J::array();
            for (auto& [key, def] : defaults) {
                auto oi = ov.find(key);
                const auto presets = i18n.defaultTemplates(loc, key);
                const std::string presetStyle = presentationStyleName(IAdapter::presentationStyle());
                arr.push_back(J{
                    {"key", key},
                    {"group", key.substr(0, key.find('.'))},
                    {"default", presets[presetStyle]["value"]},
                    {"override", oi != ov.end() ? J(oi->second) : J(nullptr)},
                    {"format", oi != ov.end() ? ovFormat[key] : "plain"},
                    {"defaultFormat", presets[presetStyle]["format"]},
                    {"presets", presets}, {"presetStyle", presetStyle},
                    {"v2key", legacyv2::v2KeyFor(key)}
                });
                arr.back().update(outcomeTextMetadata(i18n, loc, key));
            }
            // Override-only keys not in the bundle (e.g. imported legacy.* orphans).
            for (auto& [key, val] : ov) {
                if (defaults.count(key)) continue;
                arr.push_back(J{
                    {"key", key},
                    {"group", key.substr(0, key.find('.'))},
                    {"default", ""},
                    {"override", val},
                    {"format", ovFormat[key]},
                    {"defaultFormat", "plain"},
                    {"v2key", legacyv2::v2KeyFor(key)}
                });
            }
            jsonReply(ok(arr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    app.registerHandler("/api/legacy/texts/upgrade-report", [st](Req, CB&& cb) {
        try {
            if (st) {
                const auto rows = st->get_all<DiceConfigRow>(orm::where(orm::c(&DiceConfigRow::key) == std::string(legacyv2::checkTextUpgradeMarker)));
                if (!rows.empty()) { jsonReply(ok(J::parse(rows.front().value)), std::move(cb)); return; }
            }
            jsonReply(ok(J{{"items", J::array()}, {"restored", 0}, {"conflicts", 0}, {"preserved", 0}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // Import a legacy Dice! V2 [DiceData] folder.  POST {dir, overwrite?}.
    // Enhanced — passes CardDeck/LuaPluginManager for reload, accepts overwrite option,
    // returns structured ImportResult for decks and mods.
    // SealDice data (a data directory or its backup zip) is recognised here too
    // and goes through sealimport::runImport, with the same request and report.
    app.registerHandler("/api/legacy/import", [&db, &cfg, &i18n, &replyMgr, &cardDeck, &luaMod, &jsMod, &cmdRouter](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string dir = j.value("dir", "");
            if (dir.empty()) { jsonReply(fail("dir required"), std::move(cb)); return; }
            const auto source = migration_resources::fromUtf8(dir);
            const bool seal = sealimport::recognizes(source);
            legacyv2::ImportOptions opts;
            opts.overwrite = j.value("overwrite", false);
            opts.overwriteData = j.value("overwrite_data", false);
            if (j.contains("session_mappings")) {
                const auto& mappings = j["session_mappings"];
                if (!mappings.is_object() || mappings.size() > 1000) {
                    jsonReply(fail("跨群团务衔接选择格式无效"), std::move(cb)); return;
                }
                for (const auto& [key, value] : mappings.items()) {
                    if (key.size() != 16 || !std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isxdigit(c); })
                        || !value.is_string() || value.get_ref<const std::string&>().size() > 256) {
                        jsonReply(fail("跨群团务衔接选择格式无效"), std::move(cb)); return;
                    }
                    opts.sessionMappings[key] = value.get<std::string>();
                }
            }
            opts.targetAdapterId = j.value("target_adapter_id", std::string());
            if (!opts.targetAdapterId.empty()) {
                if (!std::all_of(opts.targetAdapterId.begin(), opts.targetAdapterId.end(), [](unsigned char c){ return c >= '0' && c <= '9'; })) {
                    jsonReply(fail("无效的迁移目标账号"), std::move(cb)); return;
                }
                const auto rows = db.getStorage()->get_all<AdapterRow>(orm::where(
                    orm::c(&AdapterRow::id) == std::stoi(opts.targetAdapterId)), orm::limit(1));
                if (rows.empty()) { jsonReply(fail("迁移目标账号不存在"), std::move(cb)); return; }
                opts.targetPlatform = adapterTypeToString(static_cast<AdapterType>(rows.front().type));
                if (!seal && opts.targetPlatform != "onebot_v11" && opts.targetPlatform != "milky") {
                    jsonReply(fail("旧 QQ 数字身份只能直接迁入 OneBot 或 Milky"), std::move(cb)); return;
                }
            }
            if (!seal) if (const auto reason = migration_report::validateRoot(source); !reason.empty()) {
                jsonReply(fail(reason), std::move(cb)); return;
            }
            std::filesystem::path beforeImport; std::string backupError;
            if (!backup::createArchive(db, cfg.configPath(), beforeImport, backupError)) {
                jsonReply(fail("迁移前备份失败，未开始导入: " + backupError), std::move(cb)); return;
            }
            opts.beforeImportBackup = migration_resources::utf8(beforeImport);
            if (seal) {
                sealimport::Hooks hooks;
                hooks.kvGet = [&jsMod](const std::string& key) -> std::optional<std::string> {
                    static const std::string missing = "\x1f missing";
                    auto value = jsMod.kvGet(key, missing);
                    return value == missing ? std::nullopt : std::optional<std::string>(std::move(value));
                };
                hooks.kvSet = [&jsMod](const std::string& key, const std::string& value) { jsMod.kvSet(key, value); };
                // 刚安装时插件管理指向尚不存在的旧目录，改用标准目录。
                if (const auto current = jsMod.pluginDir(); !current.empty() && std::filesystem::is_directory(migration_resources::fromUtf8(current)))
                    hooks.pluginDir = current;
                const J report = sealimport::runImport(db, cfg, i18n, replyMgr, source, &cardDeck, hooks, opts);
                cmdRouter.reloadSensitiveWordRules();
                CommandRouter::reloadRulePacks({"rules", "data/rules"});
                CommandRouter::loadHelpDocs();
                jsMod.reload(hooks.pluginDir);
                CommandRouter::reloadJsGameSystems(jsMod.gameSystemTemplates());
                jsonReply(ok(report), std::move(cb)); return;
            }
            std::vector<std::string> availableHelp;
            availableHelp = cmdRouter.helpKeys(Locale::kZhHans);
            J report = legacyv2::runImport(db, cfg, i18n, replyMgr, dir, &cardDeck, &luaMod, opts, availableHelp);
            if (report.value("ok", false)) {
                cmdRouter.reloadSensitiveWordRules();
                if (report.value("complete", false) && j.value("remove_marker_on_success", false)) {
                    std::error_code markerError;
                    const auto marker = source / ".bdc-import-pending";
                    const bool removed = migration_resources::safePath(source, marker)
                        && std::filesystem::is_regular_file(marker, markerError) && std::filesystem::remove(marker, markerError);
                    report["marker_removed"] = removed;
                    if (markerError) report["marker_remove_error"] = markerError.message();
                }
            }
            // Partial results must remain visible/downloadable, not disappear
            // behind a generic error. report.ok/complete are authoritative.
            jsonReply(ok(report), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Full local backup. The archive contains the complete split config/
    // directory and runtime data/ after all SQLite WAL stores are checkpointed.
    app.registerHandler("/api/backup/export", [&db, &cfg](Req, CB&& cb) {
        try {
            std::filesystem::path archive; std::string error;
            if (!backup::createArchive(db, cfg.configPath(), archive, error)) { jsonReply(fail(error), std::move(cb)); return; }
            auto resp = drogon::HttpResponse::newFileResponse(archive.string());
            resp->setContentTypeString("application/zip");
            resp->addHeader("Content-Disposition", "attachment; filename=\"" + archive.filename().string() + "\"");
            cb(resp);
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // Create a server-side archive. Downloading is deliberately a separate
    // action so operators can keep a local restore point without a browser.
    app.registerHandler("/api/backup/create", [&db, &cfg](Req req, CB&& cb) {
        try {
            const J body = req->body().empty() ? J::object() : J::parse(req->body());
            const backup::Selection selection = body.contains("selection")
                ? backup::Selection::fromJson(body["selection"]) : backup::Selection::full();
            std::filesystem::path archive; std::string error;
            if (!backup::createArchive(db, cfg.configPath(), archive, error, selection)) { jsonReply(fail(error), std::move(cb)); return; }
            std::error_code ec;
            jsonReply(ok(J{{"name", archive.filename().string()}, {"size", std::filesystem::file_size(archive, ec)},
                           {"automatic", false}, {"selection", selection.toJson()}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Stored backup management.  Archives remain in data/backups/ after download so
    // the WebUI can list, download again, or delete them later.
    app.registerHandler("/api/backup/list", [](Req, CB&& cb) {
        jsonReply(ok(backup::listArchives()), std::move(cb));
    }, {drogon::Get});
    app.registerHandler("/api/backup/download", [](Req req, CB&& cb) {
        try {
            const std::string name = req->getParameter("name");
            if (!backup::isSafeArchiveName(name)) { jsonReply(fail("无效的备份文件名"), std::move(cb)); return; }
            const bool automatic = req->getParameter("automatic") == "1";
            const auto path = backup::archiveDirectory(automatic) / name;
            std::error_code ec;
            if (!std::filesystem::is_regular_file(path, ec)) { jsonReply(fail("备份文件不存在"), std::move(cb)); return; }
            auto resp = drogon::HttpResponse::newFileResponse(path.string());
            resp->setContentTypeString("application/zip");
            resp->addHeader("Content-Disposition", "attachment; filename=\"" + name + "\"");
            cb(resp);
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});
    app.registerHandler("/api/backup/{1}", [](Req req, CB&& cb, const std::string& name) {
        try {
            std::string error;
            if (!backup::deleteArchive(name, req->getParameter("automatic") == "1", error)) { jsonReply(fail(error), std::move(cb)); return; }
            jsonReply(ok(), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Delete});

    app.registerHandler("/api/backup/config", [&cfg](Req, CB&& cb) {
        const backup::Selection selection = backup::Selection::fromJson(
            cfg.get<J>("backup/auto_selection", J::object()));
        jsonReply(ok(J{{"enabled", cfg.get<bool>("backup/auto_enabled", true)},
                       {"schedule", cfg.get<std::string>("backup/auto_schedule", "interval")},
                       {"intervalHours", cfg.get<int>("backup/auto_interval_hours", 24)},
                       {"dailyTime", cfg.get<std::string>("backup/auto_daily_time", "04:00")},
                       {"keepDays", cfg.get<int>("backup/auto_keep_days", 7)},
                       {"selection", selection.toJson()},
                       {"lastAutoAt", cfg.get<long long>("backup/auto_last_at", 0)}}), std::move(cb));
    }, {drogon::Get});
    app.registerHandler("/api/backup/config", [&cfg](Req req, CB&& cb) {
        try {
            const J j = J::parse(req->body());
            const bool enabled = j.value("enabled", true);
            const std::string schedule = j.value("schedule", std::string("interval"));
            const int hours = j.value("intervalHours", 24);
            const std::string daily = j.value("dailyTime", std::string("04:00"));
            const int keepDays = j.value("keepDays", 7);
            const backup::Selection selection = backup::Selection::fromJson(j.value("selection", J::object()));
            const bool validTime = daily.size() == 5 && daily[2] == ':' &&
                std::isdigit(static_cast<unsigned char>(daily[0])) && std::isdigit(static_cast<unsigned char>(daily[1])) &&
                std::isdigit(static_cast<unsigned char>(daily[3])) && std::isdigit(static_cast<unsigned char>(daily[4])) &&
                std::stoi(daily.substr(0, 2)) < 24 && std::stoi(daily.substr(3, 2)) < 60;
            if ((schedule != "interval" && schedule != "daily") || hours < 1 || hours > 720 || keepDays < 1 || keepDays > 3650 || !validTime) {
                jsonReply(fail("自动备份配置无效"), std::move(cb)); return;
            }
            cfg.set<bool>("backup/auto_enabled", enabled);
            cfg.set<std::string>("backup/auto_schedule", schedule);
            cfg.set<int>("backup/auto_interval_hours", hours);
            cfg.set<std::string>("backup/auto_daily_time", daily);
            cfg.set<int>("backup/auto_keep_days", keepDays);
            cfg.set<J>("backup/auto_selection", selection.toJson());
            if (!cfg.save()) { jsonReply(fail("保存自动备份配置失败"), std::move(cb)); return; }
            jsonReply(ok(), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Restore is deliberately staged instead of touching live stores.  The
    // next process start applies it before opening config/database and keeps a
    // rollback copy of the current data directory.
    app.registerHandler("/api/backup/restore-stored", [](Req req, CB&& cb) {
        try {
            const J body = J::parse(req->body());
            const std::string name = body.value("name", std::string());
            const bool automatic = body.value("automatic", false);
            std::string error;
            if (!backup::stageStoredRestore(name, automatic, error)) { jsonReply(fail(error), std::move(cb)); return; }
            jsonReply(ok(J{{"restartRequired", true}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});
    app.registerHandler("/api/backup/restore", [](Req req, CB&& cb) {
        try {
            constexpr size_t kMaxBackupBytes = 2ull * 1024 * 1024 * 1024;
            if (req->body().size() > kMaxBackupBytes) { jsonReply(fail("备份文件超过 2 GiB 上限"), std::move(cb)); return; }
            std::string error;
            if (!backup::stageRestore(std::string(req->body()), error)) { jsonReply(fail(error), std::move(cb)); return; }
            jsonReply(ok(J{{"restartRequired", true}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Upload a user deck file. Filenames are flat and the full deck catalog is
    // re-scanned so entries removed by an overwrite disappear immediately.
    app.registerHandler("/api/decks/upload", [&cardDeck](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string filename = j.value("filename", "");
            std::string content = j.value("content", "");
            if (filename.empty() || content.empty()) {
                jsonReply(fail("filename and content required"), std::move(cb)); return;
            }
            if (!deck_files::isSafeDeckFilename(filename)) {
                jsonReply(fail("牌堆文件名无效；支持 .json、.jsonc、.yaml、.yml、.toml 文件"), std::move(cb)); return;
            }
            // 其他格式，以及带注释的 JSON，转换成标准 JSON 后保存。
            if (deck_files::jsonFilename(filename) != filename || !J::accept(content)) {
                content = deck_files::parseDeck(filename, content).dump(2) + "\n";
                filename = deck_files::jsonFilename(filename);
            }
            // Validate JSON structure
            std::string validationError = legacyv2::validateDeckJson(content);
            if (!validationError.empty()) {
                jsonReply(fail("invalid deck JSON: " + validationError), std::move(cb)); return;
            }
            namespace fs = std::filesystem;
            fs::path decksDir = "data/decks";
            fs::create_directories(decksDir);
            fs::path target = decksDir / u8p(filename);
            std::ofstream out(target, std::ios::binary);
            out << content;
            out.close();
            if (!out) { jsonReply(fail("无法写入牌堆文件"), std::move(cb)); return; }
            cardDeck.reload({"decks", "data/decks"});
            jsonReply(ok(J{{"filename", filename}, {"total_decks", cardDeck.deckCount()}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Upload a mod file (Lua/json/zip). 归位语义统一走 LuaPluginManager::importUpload
    //（旧实现把 zip 原样落盘不解压，产生既加载不了也删不掉的孤儿文件）。
    app.registerHandler("/api/mods/upload", [&cfg, &luaMod](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string filename = j.value("filename", "");
            std::string content = j.value("content", "");
            if (filename.empty() || content.empty()) {
                jsonReply(fail("filename and content required"), std::move(cb)); return;
            }
            // Content may be base64-encoded (dataURL, for binary files like .zip)
            std::string bytes;
            if (content.rfind("data:", 0) == 0) {
                size_t comma = content.find(',');
                if (comma != std::string::npos) content = content.substr(comma + 1);
                bytes = drogon::utils::base64Decode(content);
            } else bytes = content;
            const bool dryRun = j.value("dry_run", false);
            std::string err; std::vector<std::string> names, perms, risks;
            if (!dryRun) {
                // 真正安装时才校验签名；预检只展示权限/风险，避免"未签名"阻断检查。
                std::string verr;
                if (!dice::pluginverify::verify(cfg.get<std::string>("dice/plugin_verify_key", ""),
                                                bytes, j.value("signature", std::string()), verr)) {
                    jsonReply(fail(verr), std::move(cb)); return;
                }
            }
            if (!luaMod.importUpload(filename, bytes, &err, &names, dryRun, &perms, &risks)) { jsonReply(fail(err), std::move(cb)); return; }
            if (dryRun) {
                jsonReply(ok(J{{"dry_run", true}, {"permissions", perms}, {"risks", risks}}), std::move(cb));
                return;
            }
            luaMod.reload();
            jsonReply(ok(J{{"filename", filename}, {"imported", names}, {"permissions", perms}, {"risks", risks}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 可选插件签名公钥（PEM）。空 = 不校验。签名工具 tools/sign-plugin.py。
    app.registerHandler("/api/system/plugin-verify", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                std::string key = j.value("public_key", std::string());
                cfg.set<std::string>("dice/plugin_verify_key", key);
                cfg.save();
            }
            jsonReply(ok(J{{"enabled", !cfg.get<std::string>("dice/plugin_verify_key", "").empty()},
                           {"public_key", cfg.get<std::string>("dice/plugin_verify_key", "")}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});


    // T8: JS 插件网络访问——默认放行（对齐海豹裸 fetch）；strict=true 恢复 api_enabled+白名单拦截。
    app.registerHandler("/api/system/js-fetch", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                cfg.set<bool>("dice/js_fetch_strict", j.value("strict", false));
                cfg.save();
            }
            jsonReply(ok(J{{"strict", cfg.get<bool>("dice/js_fetch_strict", false)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // Development roadmap (rendered as a progress page in the web admin).
    app.registerHandler("/api/roadmap", [](Req, CB&& cb) {
        std::string content;
        for (const char* p : {"docs/roadmap.md", "../docs/roadmap.md", "roadmap.md"}) {
            std::ifstream f(p);
            if (f) { std::stringstream ss; ss << f.rdbuf(); content = ss.str(); break; }
        }
        if (content.empty()) { jsonReply(fail("roadmap not found"), std::move(cb)); return; }
        jsonReply(ok(J{{"content", content}}), std::move(cb));
    }, {drogon::Get});

    app.registerHandler("/api/system/settings", [&cfg](Req, CB&& cb) {
        jsonReply(ok(J{
            {"host", cfg.get<std::string>("server/host","0.0.0.0")},
            {"port", cfg.get<int>("server/port",18088)},
            {"log_level", cfg.get<std::string>("server/log_level","info")},
            {"hot_reload", cfg.get<bool>("hot_reload/enabled",true)}
        }), std::move(cb));
    }, {drogon::Get});

    // Original Dice! compatible sensitive-word command filtering.
    // GET returns the editable custom rules, PUT atomically replaces them, and
    // POST tests text with the same server-side normalizer used by live traffic.
    app.registerHandler("/api/system/censor", [&cfg, &cmdRouter](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Post) {
                const auto body = J::parse(req->body(), nullptr, false);
                if (!body.is_object() || !body.contains("text") || !body["text"].is_string()) {
                    jsonReply(fail("text must be a string"), std::move(cb)); return;
                }
                const std::string text = body["text"].get<std::string>();
                if (text.empty() || text.size() > 4096) {
                    jsonReply(fail("text must contain 1-4096 bytes"), std::move(cb)); return;
                }
                auto settings = censor::load(cfg);
                settings.enabled = true;  // allow testing rules before enabling live interception
                const auto match = censor::search(settings, text);
                jsonReply(ok(J{{"matched", match.found()},
                               {"level", static_cast<int>(match.level)},
                               {"level_name", censor::levelName(match.level)},
                               {"count", match.words.size()}}), std::move(cb));
                return;
            }

            if (req->method() == drogon::Put) {
                const auto body = J::parse(req->body(), nullptr, false);
                if (!body.is_object() || !body.contains("enabled") || !body["enabled"].is_boolean() ||
                    !body.contains("rules") || !body["rules"].is_array()) {
                    jsonReply(fail("enabled(bool) and rules(array) required"), std::move(cb)); return;
                }
                if (body["rules"].size() > 5000) {
                    jsonReply(fail("at most 5000 rules are allowed"), std::move(cb)); return;
                }
                J words = J::object();
                std::set<std::string> normalized;
                for (const auto& rule : body["rules"]) {
                    if (!rule.is_object() || !rule.contains("word") || !rule["word"].is_string() ||
                        !rule.contains("level") || !rule["level"].is_number_integer()) {
                        jsonReply(fail("each rule requires word(string) and level(integer)"),
                                  std::move(cb)); return;
                    }
                    const std::string word = rule["word"].get<std::string>();
                    const int level = rule["level"].get<int>();
                    const std::string key = censor::normalize(word);
                    if (!censor::validRuleWord(word) || level < 0 || level > 5 || !normalized.insert(key).second) {
                        jsonReply(fail("invalid or duplicate rule"), std::move(cb)); return;
                    }
                    words[word] = level;
                }
                cfg.set("dice/censor", J{{"enabled", body["enabled"].get<bool>()}, {"words", words}});
                if (!cfg.save()) {
                    jsonReply(fail("failed to save censor settings"), std::move(cb)); return;
                }
                cmdRouter.reloadSensitiveWordRules();
            }

            const auto settings = censor::load(cfg);
            J rules = J::array();
            for (const auto& rule : settings.rules)
                rules.push_back(J{{"word", rule.word}, {"level", static_cast<int>(rule.level)},
                                  {"level_name", censor::levelName(rule.level)}});
            jsonReply(ok(J{{"enabled", settings.enabled}, {"rules", rules},
                           {"max_rules", 5000}}), std::move(cb));
        } catch (const std::exception& e) {
            jsonReply(fail(e.what()), std::move(cb));
        }
    }, {drogon::Get, drogon::Put, drogon::Post});

    // 统一时区：server/timezone_minutes（相对 UTC 的分钟偏移，东为正；
    // null = 跟随系统本地时区）。日志上传/展示、审计、备份名、定时任务等
    // 面向用户的时间统一用它。
    app.registerHandler("/api/system/timezone", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body(), nullptr, false);
                if (!j.is_object() || !j.contains("offset_minutes")) {
                    jsonReply(fail("offset_minutes required"), std::move(cb)); return;
                }
                int minutes = (std::numeric_limits<int>::min)();
                if (j["offset_minutes"].is_number()) {
                    minutes = j["offset_minutes"].get<int>();
                    if (minutes < -720 || minutes > 840) {
                        jsonReply(fail("offset must be between -720 and 840 minutes"), std::move(cb)); return;
                    }
                } else if (!j["offset_minutes"].is_null()) {
                    jsonReply(fail("offset_minutes must be a number or null"), std::move(cb)); return;
                }
                cfg.set<int>("server/timezone_minutes", minutes);
                cfg.save();
                utils::setTimezoneOffset(minutes);
            }
            int minutes = cfg.get<int>("server/timezone_minutes", (std::numeric_limits<int>::min)());
            jsonReply(ok(J{
                {"offset_minutes", minutes == (std::numeric_limits<int>::min)() ? J(nullptr) : J(minutes)},
                {"effective_offset_minutes", utils::effectiveTimezoneOffsetMinutes()},
            }), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ── Dashboard ─────────────────────────────────────────────
    // Live host metrics for the dashboard server-info curve (polled frequently).
    // ?since=<unix 秒> 只返回更新的样本，前端轮询不必每次取回整小时的历史。
    app.registerHandler("/api/system/sysinfo", [&db](Req req, CB&& cb) {
        J out = sysInfoJson(db.path());
        int64_t since = 0;
        try { const auto raw = req->getParameter("since"); if (!raw.empty()) since = std::stoll(raw); } catch (...) {}
        const bool performance = req->getParameter("performance") == "1";
        int64_t first = 0;
        auto samples = sysinfo::HistorySampler::instance().since(since, performance ? &first : nullptr);
        out["history"] = sysinfo::historyJson(samples, first, performance);
        jsonReply(ok(out), std::move(cb));
    }, {drogon::Get});

    // 诊断包。GET：面板确认核心支持；POST：生成 zip（App 可在请求里附上自己的
    // 版本、最近请求与错误日志）。打包可能要几秒，放到后台线程，不占请求循环。
    app.registerHandler("/api/system/diagnostics", [&db, &cfg, &adapterMgr](Req req, CB&& cb) {
        if (req->method() == drogon::Get) {
            jsonReply(ok(J{{"maxHours", 168}}), std::move(cb));
            return;
        }
        J body = req->body().empty() ? J::object() : J::parse(req->body(), nullptr, false);
        if (!body.is_object()) { jsonReply(fail("invalid JSON request"), std::move(cb)); return; }
        diag::BundleOptions options;
        if (body.contains("hours") && body["hours"].is_number_integer())
            options.hours = std::clamp(body["hours"].get<int>(), 1, 168);
        if (body.contains("mask") && body["mask"].is_boolean()) options.mask = body["mask"].get<bool>();

        diag::BundleInput input;
        std::string bn = std::to_string(buildNumber());
        while (bn.size() < 3) bn = "0" + bn;
        input.summary = {{"version", versionString()}, {"prerelease", isPrerelease()}, {"buildNumber", bn},
                         {"buildTime", buildTime()}, {"apiLevel", kApiLevel},
                         {"uptimeSeconds", static_cast<int64_t>(std::time(nullptr) - utils::getStartupEpoch())}};
        try { input.summary["system"] = sysInfoJson(db.path()); } catch (...) {}
        // 适配器状态：文字只留短的、键名不像密钥的。
        std::function<J(const J&, const std::string&)> safeStatus = [&](const J& value, const std::string& key) -> J {
            std::string lower = key;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return std::tolower(c); });
            for (const char* secret : {"token", "secret", "password", "passwd", "key", "cookie", "sign", "auth", "credential", "ticket"})
                if (lower.find(secret) != std::string::npos) return value.is_null() ? J() : J("<hidden>");
            if (value.is_object()) {
                J out = J::object();
                for (auto it = value.begin(); it != value.end(); ++it) out[it.key()] = safeStatus(it.value(), it.key());
                return out;
            }
            if (value.is_array()) {
                J out = J::array();
                for (const auto& item : value) out.push_back(safeStatus(item, key));
                return out;
            }
            if (value.is_string() && value.get_ref<const std::string&>().size() > 160) return J("<long text>");
            return value;
        };
        for (const auto& a : adapterMgr.allAdapters()) {
            if (!a) continue;
            J row{{"id", a->id()}, {"name", a->name()}, {"platform", a->platform()}, {"version", a->version()},
                  {"connected", a->isConnected()}, {"connectionStatus", a->connectionStatus()},
                  {"lastError", a->lastError()}, {"loginId", a->getLoginId()}};
            try { row["status"] = safeStatus(a->getStatus(), {}); } catch (...) {}
            try { row["capabilities"] = a->capabilities(); } catch (...) {}
            input.adapters.push_back(std::move(row));
        }
        try { input.settings = cfg.getAll(); } catch (...) {}
        input.logDir = std::filesystem::path("data") / "logs" / "app";
        input.crashDir = std::filesystem::path("data") / "logs";
        if (body.contains("client") && body["client"].is_object()) input.client = body["client"];
        if (body.contains("clientLogs") && body["clientLogs"].is_array()) {
            size_t budget = 8u * 1024 * 1024;
            for (const auto& log : body["clientLogs"]) {
                if (!log.is_object() || !log.contains("name") || !log["name"].is_string() ||
                    !log.contains("content") || !log["content"].is_string()) continue;
                const auto& content = log["content"].get_ref<const std::string&>();
                if (content.size() > budget) continue;
                budget -= content.size();
                input.clientLogs.emplace_back(log["name"].get<std::string>(), content);
            }
        }
        std::thread([input = std::move(input), options, cb = std::move(cb)]() mutable {
            try {
                auto zip = diag::buildBundle(input, options);
                auto resp = drogon::HttpResponse::newHttpResponse();
                resp->setStatusCode(drogon::k200OK);
                resp->setContentTypeString("application/zip");
                resp->addHeader("Content-Disposition", "attachment; filename=\"dicenext-diagnostics.zip\"");
                resp->setBody(std::move(zip));
                cb(resp);
            } catch (const std::exception& e) {
                jsonReply(fail(std::string("诊断包生成失败：") + e.what()), std::move(cb));
            }
        }).detach();
    }, {drogon::Get, drogon::Post});

    // 平台能力位：{platform: {kick,ban,poke,friends,...}}。前端按能力显示/隐藏
    // 群管按钮等，禁止按 platform 字符串硬编码猜功能。
    app.registerHandler("/api/platform-caps", [&adapterMgr](Req, CB&& cb) {
        J caps = J::object();
        for (auto& a : adapterMgr.allAdapters()) {
            if (!a || caps.contains(a->platform())) continue;
            auto platform = a->capabilities();
            platform["message_reply"] = a->supportsMessageReply();
            caps[a->platform()] = std::move(platform);
        }
        jsonReply(ok(caps), std::move(cb));
    }, {drogon::Get});

    app.registerHandler("/api/dashboard/logs", [](Req req, CB&& cb) {
        cb(dashboardLogsResponse(req));
    }, {drogon::Get});

    app.registerHandler("/api/dashboard/stats", [st, lst, &adapterMgr, &db](Req req, CB&& cb) {
        // 与跑团记录页一致：status 0 为进行中，总量包含暂停和已结束。
        int activeLogs = 0, totalLogs = 0;
        try {
            if (lst) {
                totalLogs = static_cast<int>(lst->count<GameLogRow>());
                activeLogs = static_cast<int>(lst->count<GameLogRow>(
                    orm::where(orm::c(&GameLogRow::status) == static_cast<int>(GameLogStatus::kActive))));
            }
        } catch (...) {}
        try {
            int adapters = (int)st->count<AdapterRow>();
            int rules    = (int)st->count<ReplyRuleRow>();

            int connectedCount = 0;
            for (auto& a : adapterMgr.allAdapters())
                if (a->isConnected()) ++connectedCount;
            // Read last 20 lines from log file for dashboard display
            J logs = J::array();
            auto readRecentLogs = []() -> J {
                // New records have independent module/level/diagnostic fields.
                // Legacy installations keep the bounded text-file fallback.
                auto current = recentLogRecords(500);
                if (!current.empty()) return current;
                J arr = J::array();
                // 运行日志已迁到 data/logs/app/dice-<启动时间戳>_<日期>.log，且每次启动+每日
                // 切割成新文件（#31）。首页要读「最新的那个」，否则会卡在旧文件/旧路径。
                namespace fs = std::filesystem; std::error_code ec;
                fs::path logFile; fs::file_time_type newest{};
                for (const char* dir : {"data/logs/app", "../data/logs/app"}) {
                    if (!fs::is_directory(dir, ec)) continue;
                    for (const auto& e : fs::directory_iterator(dir, ec)) {
                        if (!e.is_regular_file(ec)) continue;
                        const std::string name = dnx_u8str(e.path().filename());
                        if (name.rfind("dice-", 0) != 0 || e.path().extension() != ".log") continue;
                        auto t = e.last_write_time(ec);
                        if (logFile.empty() || t > newest) { newest = t; logFile = e.path(); }
                    }
                    if (!logFile.empty()) break;   // 第一个存在的目录里取最新即可
                }
                std::ifstream f;
                if (!logFile.empty()) f.open(logFile);
                if (!f) { f.open("logs/dice.log"); }          // 兼容旧位置
                if (!f) { f.open("../logs/dice.log"); }
                if (!f) return arr;
                // Dashboard polling must not scan/retain an entire day's log.
                constexpr std::streamoff tailBytes = 512 * 1024;
                f.seekg(0, std::ios::end);
                const auto bytes = f.tellg();
                if (bytes > tailBytes) {
                    f.seekg(bytes - tailBytes);
                    std::string partial;
                    std::getline(f, partial); // discard the cut-off first line
                } else { f.seekg(0); }
                std::vector<std::string> lines;
                std::string line;
                while (f.tellg() < bytes && std::getline(f, line)) {
                    // Strip invalid UTF-8 bytes to avoid JSON serialization errors
                    std::string clean;
                    for (size_t j = 0; j < line.size(); ) {
                        unsigned char c = line[j];
                        if (c < 0x80) { clean += c; ++j; }
                        else if (c < 0xC0) { ++j; }  // orphan continuation — skip
                        else if (c < 0xE0) { if (j+1<line.size()) { clean += line.substr(j,2); } j+=2; }
                        else if (c < 0xF0) { if (j+2<line.size()) { clean += line.substr(j,3); } j+=3; }
                        else { if (j+3<line.size()) { clean += line.substr(j,4); } j+=4; }
                    }
                    // A new entry begins with "[YYYY-MM-DD HH:MM:SS.mmm]". Anything
                    // else is a continuation of a multi-line message (换行消息) —
                    // fold it back into the previous entry, joined by a newline, so
                    // it shows as ONE log line in the WebUI instead of splitting.
                    bool isNewEntry = clean.size() > 24 && clean[0] == '[' && clean[24] == ']'
                                      && clean[5] == '-' && clean[8] == '-' && clean[11] == ' ';
                    if (!isNewEntry && !lines.empty()) {
                        lines.back() += "\n" + clean;
                    } else if (!clean.empty()) {
                        lines.push_back(clean);
                    }
                }
                int start = (int)lines.size() - 100;
                if (start < 0) start = 0;
                for (int i = start; i < (int)lines.size(); ++i) {
                    // Parse "[2026-06-14 13:52:54.340] [info] [dice] message"
                    std::string ts, lvl, module, msg = lines[i];
                    if (msg.size() > 26 && msg[0] == '[') {
                        ts = msg.substr(1, 23);  // 2026-06-14 13:52:54.340
                        auto lvlEnd = msg.find(']', 25);
                        if (lvlEnd != std::string::npos) {
                            lvl = msg.substr(27, lvlEnd - 27); // info/warn/error
                            auto diceEnd = msg.find(']', lvlEnd + 1);
                            if (diceEnd != std::string::npos) {
                                module = msg.substr(lvlEnd + 3, diceEnd - lvlEnd - 3);
                                msg = msg.substr(diceEnd + 2);
                            }
                        }
                    }
                    lvl = std::string(logLevelName(parseLogLevel(lvl)));
                    std::transform(lvl.begin(), lvl.end(), lvl.begin(), [](unsigned char c) { return std::tolower(c); });
                    arr.push_back({
                        {"id", std::to_string(i)},
                        {"timestamp", ts},
                        {"level", lvl.empty() ? "info" : lvl},
                        {"module", module.empty() ? "系统" : module}, {"message", msg}
                    });
                }
                return arr;
            };
            int playerCount = 0, groupCount = 0;
            audienceCounts(st, playerCount, groupCount);
            jsonReply(ok(J{
                {"uptime_seconds", static_cast<int>(std::time(nullptr) - utils::getStartupEpoch())},
                {"active_connections", connectedCount},
                {"player_count", playerCount},
                {"group_count", groupCount},
                {"active_logs", activeLogs},
                {"total_logs", totalLogs},
                {"total_adapters", adapters},
                {"total_commands", static_cast<int>(CommandRouter::commandCount())},
                {"total_rules", rules},
                {"active_sessions", totalLogs},
                {"system", sysInfoJson(db.path())},
                {"recent_logs", req->getParameter("logs") == "0" ? J::array() : readRecentLogs()}
            }), std::move(cb));
        } catch (const std::exception&) {
            // Fallback: return stats without logs if log parsing fails
            DICE_LOG_WARN_EXCEPTION("dashboard statistics/log loading; returning fallback");
            int playerCount = 0, groupCount = 0;
            audienceCounts(st, playerCount, groupCount);
            jsonReply(ok(J{
                {"uptime_seconds", static_cast<int>(std::time(nullptr) - utils::getStartupEpoch())},
                {"active_connections", 0},
                {"player_count", playerCount},
                {"group_count", groupCount},
                {"active_logs", activeLogs},
                {"total_logs", totalLogs},
                {"total_adapters", (int)st->count<AdapterRow>()},
                {"total_commands", static_cast<int>(CommandRouter::commandCount())},
                {"total_rules", (int)st->count<ReplyRuleRow>()},
                {"active_sessions", totalLogs},
                {"system", sysInfoJson(db.path())},
                {"recent_logs", J::array()}
            }), std::move(cb));
        }
    }, {drogon::Get});

    // ── QQ 官方机器人 2.0：扫码绑定（二维码密钥仅保留在服务端） ──
    app.registerHandler("/api/adapters/qq-official/qr/start", [](Req, CB&& cb) {
        QQOfficialAdapter::beginQrLogin([cb=std::move(cb)](QQOfficialAdapter::QrResult r) mutable {
            jsonReply(r.ok ? ok(r.data) : fail(r.error), std::move(cb));
        });
    }, {drogon::Post});
    app.registerHandler("/api/adapters/qq-official/qr/{1}", [](Req, CB&& cb, const std::string& sessionId) {
        QQOfficialAdapter::pollQrLogin(sessionId, [cb=std::move(cb)](QQOfficialAdapter::QrResult r) mutable {
            jsonReply(r.ok ? ok(r.data) : fail(r.error), std::move(cb));
        });
    }, {drogon::Get});

    // QQ 官方 API v2 Webhook。不能放在 /api 下，否则登录拦截会把开放平台的回调挡成 401。
    app.registerHandler("/qq-official/webhook", [](Req req, CB&& cb) {
        auto reply = [](int status, std::string body) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setStatusCode(static_cast<drogon::HttpStatusCode>(status));
            if (!body.empty()) {
                resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
                resp->setBody(std::move(body));
            }
            return resp;
        };
        try {
            const std::string raw(req->getBody());
            auto adapter = QQOfficialAdapter::findWebhook(req->getHeader("X-Bot-Appid"));
            if (!adapter) { cb(reply(404, {})); return; }
            const auto result = adapter->acceptWebhook(
                req->getHeader("X-Signature-Timestamp"),
                req->getHeader("X-Signature-Ed25519"), raw);
            cb(reply(result.status, result.body));
        } catch (const std::exception& e) {
            DICE_LOG_WARN("QQ webhook: {}", e.what());
            cb(reply(500, {}));
        }
    }, {drogon::Post});

    // ── Adapters (DB-backed, status from AdapterManager) ──────
    app.registerHandler("/api/adapters", [st, &adapterMgr, &cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Get) {
                auto rows = st->get_all<AdapterRow>();
                J arr = J::array();
                for (auto& r : rows) {
                    auto j = adapterToJson(r, adapterMgr.lastActiveAt(std::to_string(r.id)));
                    // Inject live connection status from adapter manager
                    auto adapter = adapterMgr.getAdapter(std::to_string(r.id));
                    j["status"] = adapter ? adapter->connectionStatus() : std::string("disconnected");
                    injectLiveAdapterFields(j, adapter);
                    arr.push_back(j);
                }
                jsonReply(ok(arr), std::move(cb));
            } else if (req->method() == drogon::Post) {
                auto j = J::parse(req->body());
                AdapterRow a;
                a.name = utils::trim(j.value("name", std::string()));
                a.enabled = j.value("enabled", true);
                const std::string type = j.value("type", std::string("onebot_v11"));
                a.type = static_cast<int>(adapterTypeFromString(type));
                if (a.type == static_cast<int>(AdapterType::kUnknown)) throw std::runtime_error("不支持的适配器类型");
                const std::string heartApiKey = j.value("heartApiKey", std::string());
                if (a.type == static_cast<int>(AdapterType::kQQOfficial)) {
                    const std::string appId = j.value("appId", std::string());
                    const std::string appSecret = j.value("appSecret", std::string());
                    if (appId.empty() || appSecret.empty()) throw std::runtime_error("QQ 官方机器人需要 AppID 和 AppSecret");
                    a.connectionMode = 0; a.endpoint.clear(); a.accessToken.clear();
                    a.config = J{{"appId", appId}, {"appSecret", appSecret},
                                 {"qqNumber", j.value("qqNumber", std::string())},
                                 {"forceVerifyImageResource", j.value("forceVerifyImageResource", false)},
                                 {"subscribeGroupMemberEvents", j.value("subscribeGroupMemberEvents", false)},
                                 {"autoAcknowledgeInteractions", j.value("autoAcknowledgeInteractions", true)},
                                 {"qqRichReplies", qq_rich::style(j.value("qqRichReplies", std::string("off")))},
                                 {"qqInteractions", qq_rich::interaction(j.value("qqInteractions", std::string("links")))},
                                 {"receiveMode", requireOfficialReceiveMode(j)},
                                 {"heartApiKey", heartApiKey}}.dump();
                } else if (a.type == static_cast<int>(AdapterType::kDiscord)
                           || a.type == static_cast<int>(AdapterType::kKook)) {
                    // Token 存 accessToken 列；无 endpoint / 连接模式概念。
                    a.accessToken = j.value("accessToken", std::string());
                    if (a.accessToken.empty()) throw std::runtime_error("需要 Bot Token");
                    a.connectionMode = 0; a.endpoint.clear();
                    a.config = J{{"heartApiKey", heartApiKey}}.dump();
                } else if (a.type == static_cast<int>(AdapterType::kOpenOPQ)) {
                    // 实验性功能：没有骰子之间发的 Key 不让建，下载执行档、签名也都认这把 Key。
                    if (!openopq::validApiKey(heartApiKey))
                        throw std::runtime_error("内置登录（实验性）需要填写有效的 BDC 骰娘 API Key");
                    const std::string account = j.value("qqNumber", j.value("account", std::string()));
                    if (!openopq::validAccount(account)) throw std::runtime_error("请填写要登录的 QQ 号");
                    const std::string transport = j.value("openopqTransport", std::string(openopq::kTransportForward));
                    if (!openopq::validTransport(transport)) throw std::runtime_error("连接方式只能是 forward_ws 或 reverse_ws");
                    // openopq 的管理接口与 OneBot 正向 WS 在同一个本机端口上；反向 WS 的端口和令牌
                    // 也先分配好，以后切换连接方式不必重建账号
                    const int consolePort = openopq::pickFreeLoopbackPort();
                    const int wsPort = openopq::pickFreeLoopbackPort();
                    const std::string token = openopq::randomToken();
                    if (consolePort <= 0 || wsPort <= 0 || consolePort == wsPort || token.empty())
                        throw std::runtime_error("无法分配本机端口，请稍后重试");
                    a.connectionMode = transport == openopq::kTransportReverse ? 1 : 0;
                    a.endpoint = std::to_string(wsPort);
                    a.accessToken = token;
                    a.config = J{{"heartApiKey", heartApiKey},
                                 {"openopq", {{"account", account}, {"consolePort", consolePort},
                                              {"transport", transport}}}}.dump();
                } else if (a.type == static_cast<int>(AdapterType::kMilky)) {
                    a.endpoint = j.value("endpoint", "");
                    a.accessToken = j.value("accessToken", "");
                    if (a.endpoint.empty()) throw std::runtime_error("Milky requires an endpoint");
                    const std::string mode = j.value("connectionMode", "forward_ws");
                    if (mode != "forward_ws")
                        throw std::runtime_error("Milky currently supports WebSocket event transport only");
                    a.connectionMode = 0;
                    a.config = J{{"heartApiKey", heartApiKey},
                                 {"eventEndpoint", j.value("eventEndpoint", j.value("event_endpoint", std::string()))}}.dump();
                } else {
                    a.endpoint = j.value("endpoint", ""); a.accessToken = j.value("accessToken", "");
                    std::string mode = j.value("connectionMode", "forward_ws");
                    a.connectionMode = (mode == "reverse_ws") ? 1 : (mode == "http") ? 2 : 0;
                    a.config = J{{"heartApiKey", heartApiKey}}.dump();
                }
                {
                    J adapterCfg = J::parse(a.config, nullptr, false);
                    if (!adapterCfg.is_object()) adapterCfg = J::object();
                    updateAdapterPersonaPolicy(adapterCfg, j);
                    a.config = adapterCfg.dump();
                }
                a.id = st->insert(a);
                persistAdaptersToConfig(st, cfg);

                // Create real adapter instance and auto-start if enabled
                if (a.enabled) {
                    auto adapter = makeRuntimeAdapter(a);
                    applyScopedAdapterSettings(adapter, cfg);
                    adapterMgr.registerAdapter(adapter);
                    adapterMgr.startAdapter(std::to_string(a.id));
                }

                jsonReply(ok(adapterToJson(a, adapterMgr.lastActiveAt(std::to_string(a.id)))), std::move(cb));
            } else { jsonReply(fail("Method not allowed"), std::move(cb)); }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});

    // PUT/DELETE /api/adapters/{id}
    app.registerHandler("/api/adapters/{1}", [st, &adapterMgr, &cfg](Req req, CB&& cb, const std::string& id) {
        try {
            int aid = std::stoi(id);
            if (req->method() == drogon::Put || req->method() == drogon::Patch) {
                auto j = J::parse(req->body());
                auto a = st->get<AdapterRow>(aid);
                J adapterCfg = J::parse(a.config, nullptr, false);
                if (!adapterCfg.is_object()) adapterCfg = J::object();
                bool runtimeConfigChanged = false;
                if (j.contains("name") && j["name"].is_string()) {
                    a.name = utils::trim(j["name"].get<std::string>());
                }
                if (a.type == static_cast<int>(AdapterType::kQQOfficial)) {
                    if (j.contains("appId")) { runtimeConfigChanged = runtimeConfigChanged || adapterCfg.value("appId", std::string()) != j["appId"].get<std::string>(); adapterCfg["appId"] = j["appId"]; }
                    if (j.contains("appSecret") && j["appSecret"].is_string() && !j["appSecret"].get<std::string>().empty()) { runtimeConfigChanged = runtimeConfigChanged || adapterCfg.value("appSecret", std::string()) != j["appSecret"].get<std::string>(); adapterCfg["appSecret"] = j["appSecret"]; }
                    if (j.contains("qqNumber") && j["qqNumber"].is_string()) {
                        runtimeConfigChanged = runtimeConfigChanged || adapterCfg.value("qqNumber", std::string()) != j["qqNumber"].get<std::string>();
                        adapterCfg["qqNumber"] = j["qqNumber"];
                    }
                    if (j.contains("forceVerifyImageResource") && j["forceVerifyImageResource"].is_boolean()) {
                        runtimeConfigChanged = runtimeConfigChanged || adapterCfg.value("forceVerifyImageResource", false) != j["forceVerifyImageResource"].get<bool>();
                        adapterCfg["forceVerifyImageResource"] = j["forceVerifyImageResource"];
                    }
                    for (const char* key : {"subscribeGroupMemberEvents", "autoAcknowledgeInteractions"}) if (j.contains(key)) {
                        if (!j[key].is_boolean()) throw std::runtime_error(std::string(key) + " must be a boolean");
                        runtimeConfigChanged = runtimeConfigChanged || adapterCfg.value(key, std::string(key) == "autoAcknowledgeInteractions") != j[key].get<bool>();
                        adapterCfg[key] = j[key];
                    }
                    if (j.contains("qqReceiveMode") || j.contains("receiveMode")) {
                        const auto mode = requireOfficialReceiveMode(j);
                        runtimeConfigChanged = runtimeConfigChanged || adapterCfg.value("receiveMode", std::string("gateway")) != mode;
                        adapterCfg["receiveMode"] = mode;
                    }
                    if (adapterCfg.value("appId", std::string()).empty() || adapterCfg.value("appSecret", std::string()).empty()) throw std::runtime_error("QQ 官方机器人需要 AppID 和 AppSecret");
                    for (const auto* key : {"qqRichReplies", "qqInteractions"}) if (j.contains(key)) {
                        const auto raw = j.at(key).get<std::string>();
                        const auto value = std::string(key) == "qqRichReplies" ? qq_rich::style(raw) : qq_rich::interaction(raw);
                        if (raw != value) throw std::runtime_error("Invalid QQ rich-message option");
                        runtimeConfigChanged = runtimeConfigChanged || adapterCfg.value(key, std::string()) != value;
                        adapterCfg[key] = value;
                    }
                } else if (a.type == static_cast<int>(AdapterType::kOpenOPQ)) {
                    // 端点、令牌由 DN 分配，不接受外部修改；只能换 QQ 号和 Key。
                    J opq = adapterCfg.value("openopq", J::object());
                    if (!opq.is_object()) opq = J::object();
                    if (j.contains("qqNumber") && j["qqNumber"].is_string()) {
                        const std::string account = j["qqNumber"].get<std::string>();
                        if (!openopq::validAccount(account)) throw std::runtime_error("请填写要登录的 QQ 号");
                        runtimeConfigChanged = runtimeConfigChanged || opq.value("account", std::string()) != account;
                        opq["account"] = account;
                    }
                    if (j.contains("openopqTransport") && j["openopqTransport"].is_string()) {
                        const std::string transport = j["openopqTransport"].get<std::string>();
                        if (!openopq::validTransport(transport)) throw std::runtime_error("连接方式只能是 forward_ws 或 reverse_ws");
                        if (transport == openopq::kTransportReverse && (a.endpoint.empty() || a.accessToken.empty())) {
                            // 早期建的账号没分配反向 WS 的端口和令牌，补上
                            const int wsPort = openopq::pickFreeLoopbackPort();
                            const std::string token = openopq::randomToken();
                            if (wsPort <= 0 || token.empty()) throw std::runtime_error("无法分配本机端口，请稍后重试");
                            a.endpoint = std::to_string(wsPort);
                            a.accessToken = token;
                        }
                        runtimeConfigChanged = runtimeConfigChanged ||
                            opq.value("transport", std::string(openopq::kTransportForward)) != transport;
                        opq["transport"] = transport;
                        a.connectionMode = transport == openopq::kTransportReverse ? 1 : 0;
                    }
                    adapterCfg["openopq"] = opq;
                } else {
                    if (a.type == static_cast<int>(AdapterType::kMilky)) {
                        const bool hadWebhookConfig = adapterCfg.contains("webhookBaseUrl") || adapterCfg.contains("webhook_base_url") ||
                            adapterCfg.contains("webhookToken") || adapterCfg.contains("webhook_token");
                        adapterCfg.erase("webhookBaseUrl"); adapterCfg.erase("webhook_base_url");
                        adapterCfg.erase("webhookToken"); adapterCfg.erase("webhook_token");
                        runtimeConfigChanged = runtimeConfigChanged || hadWebhookConfig;
                        if (j.contains("endpoint") && j["endpoint"].is_string()) { runtimeConfigChanged = runtimeConfigChanged || a.endpoint != j["endpoint"].get<std::string>(); a.endpoint = j["endpoint"]; }
                        if (j.contains("accessToken") && j["accessToken"].is_string()) { runtimeConfigChanged = runtimeConfigChanged || a.accessToken != j["accessToken"].get<std::string>(); a.accessToken = j["accessToken"]; }
                        if (j.contains("eventEndpoint") && j["eventEndpoint"].is_string()) { runtimeConfigChanged = runtimeConfigChanged || adapterCfg.value("eventEndpoint", std::string()) != j["eventEndpoint"].get<std::string>(); adapterCfg["eventEndpoint"] = j["eventEndpoint"]; }
                        if (a.endpoint.empty()) throw std::runtime_error("Milky requires an endpoint");
                    } else if (j.contains("endpoint") && j["endpoint"].is_string()) {
                        runtimeConfigChanged = runtimeConfigChanged || a.endpoint != j["endpoint"].get<std::string>();
                        a.endpoint = j["endpoint"];
                    }
                    if (j.contains("accessToken") && j["accessToken"].is_string()) {
                        runtimeConfigChanged = runtimeConfigChanged || a.accessToken != j["accessToken"].get<std::string>();
                        a.accessToken = j["accessToken"];
                    }
                }
                if (j.contains("heartApiKey") && j["heartApiKey"].is_string()) {
                    const std::string nextKey = j["heartApiKey"].get<std::string>();
                    if (a.type == static_cast<int>(AdapterType::kOpenOPQ)) {
                        if (!openopq::validApiKey(nextKey))
                            throw std::runtime_error("内置登录（实验性）需要有效的 BDC 骰娘 API Key");
                        runtimeConfigChanged = runtimeConfigChanged || adapterCfg.value("heartApiKey", std::string()) != nextKey;
                    }
                    adapterCfg["heartApiKey"] = nextKey;
                }
                updateAdapterPersonaPolicy(adapterCfg, j);
                a.config = adapterCfg.dump();
                bool wasEnabled = a.enabled;
                if (j.contains("enabled")) a.enabled = j["enabled"];
                if (a.type == static_cast<int>(AdapterType::kMilky)) {
                    if (j.contains("connectionMode") && j["connectionMode"].is_string()) {
                        if (j["connectionMode"].get<std::string>() != "forward_ws")
                            throw std::runtime_error("Milky currently supports WebSocket event transport only");
                    }
                    runtimeConfigChanged = runtimeConfigChanged || a.connectionMode != 0;
                    a.connectionMode = 0;
                } else if (a.type != static_cast<int>(AdapterType::kOpenOPQ) &&
                           j.contains("connectionMode") && j["connectionMode"].is_string()) {
                    std::string m = j["connectionMode"];
                    const int nextMode = (m == "reverse_ws") ? 1 : (m == "http") ? 2 : 0;
                    runtimeConfigChanged = runtimeConfigChanged || a.connectionMode != nextMode;
                    a.connectionMode = nextMode;
                }
                st->update(a);
                persistAdaptersToConfig(st, cfg);

                // Handle toggle in AdapterManager
                if (a.enabled && !wasEnabled) {
                    auto adapter = makeRuntimeAdapter(a);
                    applyScopedAdapterSettings(adapter, cfg);
                    adapterMgr.registerAdapter(adapter);
                    adapterMgr.startAdapter(std::to_string(a.id));
                } else if (a.enabled && wasEnabled && runtimeConfigChanged) {
                    adapterMgr.stopAdapter(std::to_string(a.id));
                    adapterMgr.unregisterAdapter(std::to_string(a.id));
                    auto adapter = makeRuntimeAdapter(a);
                    applyScopedAdapterSettings(adapter, cfg);
                    adapterMgr.registerAdapter(adapter);
                    adapterMgr.startAdapter(std::to_string(a.id));
                } else if (!a.enabled && wasEnabled) {
                    adapterMgr.stopAdapter(std::to_string(a.id));
                    adapterMgr.unregisterAdapter(std::to_string(a.id));
                }

                // Inject live connection status into response
                auto jj = adapterToJson(a, adapterMgr.lastActiveAt(std::to_string(a.id)));
                auto adapter = adapterMgr.getAdapter(std::to_string(a.id));
                if (adapter && j.contains("name") && j["name"].is_string()) adapter->setDisplayName(a.name);
                jj["status"] = adapter ? adapter->connectionStatus() : std::string("disconnected");
                injectLiveAdapterFields(jj, adapter);
                jsonReply(ok(jj), std::move(cb));
            } else if (req->method() == drogon::Delete) {
                const auto existing = st->get_pointer<AdapterRow>(aid);
                const bool builtinLogin = existing && existing->type == static_cast<int>(AdapterType::kOpenOPQ);
                adapterMgr.stopAdapter(std::to_string(aid));
                adapterMgr.unregisterAdapter(std::to_string(aid));
                st->remove<AdapterRow>(aid);
                if (builtinLogin) openopq::Runtime::instance().forget(std::to_string(aid));
                scoped_settings::eraseTarget(cfg, "account", id);
                persistAdaptersToConfig(st, cfg);
                jsonReply(ok(nullptr), std::move(cb));
            } else { jsonReply(fail("Method not allowed"), std::move(cb)); }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put, drogon::Delete, drogon::Patch});

    // POST /api/adapters/{id}/test — connection check
    app.registerHandler("/api/adapters/{1}/test", [st, &adapterMgr, &cfg](Req, CB&& cb, const std::string& id) {
        try {
            int aid = std::stoi(id);
            auto a = st->get<AdapterRow>(aid);
            if (a.type == static_cast<int>(AdapterType::kOpenOPQ)) {
                // 内置登录不另起一个测试进程，直接看正在跑的那个连没连上。
                auto running = adapterMgr.getAdapter(std::to_string(aid));
                const bool connected = running && running->isConnected();
                jsonReply(connected ? ok(J{{"success", true}, {"message", "连接测试成功"}})
                                    : fail("内置登录尚未上线，请扫码登录"), std::move(cb));
                return;
            }
            auto adapter = makeRuntimeAdapter(a);
            applyScopedAdapterSettings(adapter, cfg);
            adapter->start();
            std::this_thread::sleep_for(std::chrono::seconds(2));
            bool connected = adapter->isConnected();
            adapter->stop();
            jsonReply(connected ? ok(J{{"success",true},{"message","连接测试成功"}})
                                : fail(adapter->lastError().empty() ? "连接失败" : adapter->lastError()), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // GET /api/adapters/{id}/openopq — 内置登录的运行状态与二维码
    app.registerHandler("/api/adapters/{1}/openopq", [st](Req, CB&& cb, const std::string& id) {
        try {
            const auto a = st->get<AdapterRow>(std::stoi(id));
            if (a.type != static_cast<int>(AdapterType::kOpenOPQ)) throw std::runtime_error("该账号不是内置登录");
            jsonReply(ok(openopq::Runtime::instance().status(std::to_string(a.id))), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // POST /api/adapters/{id}/openopq/{login|cancel|disconnect}
    app.registerHandler("/api/adapters/{1}/openopq/{2}", [st](Req, CB&& cb, const std::string& id, const std::string& action) {
        try {
            const auto a = st->get<AdapterRow>(std::stoi(id));
            if (a.type != static_cast<int>(AdapterType::kOpenOPQ)) throw std::runtime_error("该账号不是内置登录");
            auto& runtime = openopq::Runtime::instance();
            const std::string adapterId = std::to_string(a.id);
            std::string error;
            bool done = false;
            if (action == "login") done = runtime.beginLogin(adapterId, error);
            else if (action == "cancel") done = runtime.cancelLogin(adapterId, error);
            else if (action == "disconnect") done = runtime.disconnect(adapterId, error);
            else throw std::runtime_error("未知操作");
            jsonReply(done ? ok(runtime.status(adapterId)) : fail(error), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // POST /api/adapters/{id}/reconnect — manually resume a timed-out adapter
    // (resets the reconnect backoff). The adapter stays enabled; this is NOT an un-disable.
    app.registerHandler("/api/adapters/{1}/reconnect", [st, &adapterMgr, &cfg](Req, CB&& cb, const std::string& id) {
        try {
            int aid = std::stoi(id);
            auto a = st->get<AdapterRow>(aid);
            auto adapter = adapterMgr.getAdapter(std::to_string(aid));
            if (!adapter) {
                // Not registered (e.g. was disabled) → register + start fresh.
                if (!a.enabled) { a.enabled = true; st->update(a); }
                auto na = makeRuntimeAdapter(a);
                applyScopedAdapterSettings(na, cfg);
                adapterMgr.registerAdapter(na);
                adapterMgr.startAdapter(std::to_string(a.id));
            } else {
                adapter->resumeConnection();
            }
            jsonReply(ok(J{{"success", true}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // ── Dice Rules ────────────────────────────────────────────
    app.registerHandler("/api/dice/rules", [st,&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Get) {
                jsonReply(ok(J{
                    {"coc_enabled", cfg.get<bool>("dice/rules/coc_enabled",true)},
                    {"coc_critical_range", cfg.get<int>("dice/rules/coc_critical_range",1)},
                    {"coc_fumble_range", cfg.get<int>("dice/rules/coc_fumble_range",95)},
                    {"dnd_enabled", cfg.get<bool>("dice/rules/dnd_enabled",true)},
                    {"fate_enabled", cfg.get<bool>("dice/rules/fate_enabled",false)},
                    {"l5r_enabled", cfg.get<bool>("dice/rules/l5r_enabled",false)},
                    {"default_dice_sides", cfg.get<int>("dice/rules/default_dice_sides",100)},
                    {"command_prefix", cfg.get<std::string>("dice/rules/command_prefix",".")}
                }), std::move(cb));
            } else if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                if (j.contains("coc_enabled")) cfg.set<bool>("dice/rules/coc_enabled", j["coc_enabled"]);
                if (j.contains("dnd_enabled")) cfg.set<bool>("dice/rules/dnd_enabled", j["dnd_enabled"]);
                if (j.contains("fate_enabled")) cfg.set<bool>("dice/rules/fate_enabled", j["fate_enabled"]);
                if (j.contains("default_dice_sides")) cfg.set<int>("dice/rules/default_dice_sides", j["default_dice_sides"]);
                if (j.contains("command_prefix")) cfg.set<std::string>("dice/rules/command_prefix", j["command_prefix"]);
                if (j.contains("coc_critical_range")) cfg.set<int>("dice/rules/coc_critical_range", j["coc_critical_range"]);
                if (j.contains("coc_fumble_range")) cfg.set<int>("dice/rules/coc_fumble_range", j["coc_fumble_range"]);
                cfg.save();
                jsonReply(ok(), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // Identity verification SMTP is global and separate from owner notification SMTP.
    app.registerHandler("/api/system/identity-email", [&cfg](Req req, CB&& cb) {
        try {
            const auto saved = cfg.get<J>("identity_email", J::object());
            if (req->method() == drogon::Put) {
                J updated;
                if (!identity_email::updateSettings(saved, J::parse(req->body()), updated)) {
                    jsonReply(fail("SMTP 设置无效；启用时须填写服务器、端口、账号、密码/授权码及发件人"), std::move(cb)); return;
                }
                cfg.set<J>("identity_email", updated); cfg.save();
                jsonReply(ok(identity_email::publicSettings(updated)), std::move(cb));
            } else jsonReply(ok(identity_email::publicSettings(saved)), std::move(cb));
        } catch (...) { jsonReply(fail("身份验证邮件设置无效"), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ── 可分作用域的系统设置 ────────────────────────────────────
    // 名称保留 /global 以兼容旧 WebUI；实际支持 global / adapter / account，
    // 解析优先级为帐号 > 适配器类型 > 全局。废弃的原 Dice 记录项不再暴露或写回。
    app.registerHandler("/api/system/global", [&cfg, &adapterMgr, st](Req req, CB&& cb) {
        static const J kDefaults = {
            {"silent_global", false},
            {"disabled_jrrp", false}, {"disabled_me", false}, {"disabled_deck", false},
            {"disabled_draw", false}, {"disabled_send", false}, {"disabled_help", false},
            {"deck_hide_underscore", true},
            {"listen_group_request", true}, {"listen_group_add", true},
            {"listen_friend_request", true}, {"listen_friend_add", true},
            {"listen_at_when_off", true}, {"leave_black_qq", false},
            {"listen_group_kick", false}, {"listen_group_ban", false},
            {"listen_other_dice_kick", false}, {"leave_on_mute", false},
            {"kicked_ban_inviter", false}, {"banned_ban_inviter", false},
            {"allow_official_direct_bind", false},
            {"api_enabled", false}, {"api_timeout", 5},
            {"message_format", "traditional"},
            {"qq_sn_banner", "small_red"},
            {"qq_sn_template", "> {sn}"},
            {"qq_sn_color", "#E5484D"},
            {"bot_msg", kDefaultBotMessage}, {"bot_header", ""},
            {"save_log_images", false},
            {"image_send", J{{"mode", "base64"}, {"host", ""}}},
            {"image_host", J{{"mode", "qq"}}},
            {"chat_retention_days", 7}, {"chat_persist", false},
            {"roll_stats_keep_days", 0}, {"performance_keep_days", 30},
            {"user_group", ""}, {"user_group_enforce", false}, {"user_group_invite", true},
        };
        auto platformForAccount = [st](const std::string& id) -> std::string {
            int aid = 0; try { aid = std::stoi(id); } catch (...) { return {}; }
            auto row = st->get_pointer<AdapterRow>(aid); if (!row) return {};
            if (row->type == static_cast<int>(AdapterType::kQQOfficial)) return "qq_official";
            if (row->type == static_cast<int>(AdapterType::kDiscord)) return "discord";
            if (row->type == static_cast<int>(AdapterType::kKook)) return "kook";
            if (row->type == static_cast<int>(AdapterType::kMilky)) return "milky";
            return "onebot_v11";
        };
        auto normalizeScope = [&](std::string scope, std::string target, std::string platform) {
            if (scope != "adapter" && scope != "account") scope = "global";
            if (scope == "adapter") platform = target;
            if (scope == "account") platform = platformForAccount(target);
            return std::tuple<std::string,std::string,std::string>{scope,target,platform};
        };
        auto validateValue = [](const std::string& key, const J& value) -> bool {
            if (key == "qq_sn_banner")
                return value.is_string() && qq_sn::validStyle(value.get<std::string>());
            if (key == "qq_sn_template")
                return value.is_string() && qq_sn::validTemplate(value.get<std::string>());
            if (key == "qq_sn_color")
                return value.is_string() && qq_sn::validColor(value.get<std::string>());
            if (key == "message_format")
                return value.is_string() && (value == "traditional" || value == "standard"
                    || value == "visual" || value == "card");
            if (key == "image_send")
                return value.is_object() && (value.value("mode", std::string("base64")) == "base64"
                    || value.value("mode", std::string("base64")) == "httpurl");
            if (key == "image_host") {
                const std::string mode = value.is_object() ? value.value("mode", std::string("qq")) : "";
                return mode == "qq" || mode == "none" || mode == "generic" || mode == "local";
            }
            if (key == "user_group") return value.is_string();
            if (key == "bot_msg" || key == "bot_header")
                return value.is_string() && value.get_ref<const std::string&>().size() <= 65536;
            if (key == "api_timeout") return value.is_number_integer() && value.get<int>() >= 1 && value.get<int>() <= 30;
            if (key == "chat_retention_days" || key == "roll_stats_keep_days" || key == "performance_keep_days") return value.is_number_integer() && value.get<int>() >= 0 && value.get<int>() <= 3650;
            if (kDefaults.contains(key) && kDefaults[key].is_boolean()) return value.is_boolean();
            return false;
        };
        auto refreshMessageFormats = [&]() {
            const J all = cfg.getAll();
            const std::string globalMode = all.value("dice", J::object()).value("message_format", std::string("traditional"));
            IAdapter::setPresentationStyle(presentationStyleFromString(globalMode));
            for (const auto& adapter : adapterMgr.allAdapters()) {
                J resolved = scoped_settings::resolveSection(all, "dice", adapter->platform(), adapter->id());
                adapter->setMessageFormatOverride(IAdapter::parseFormatOverride(
                    resolved.value("message_format", globalMode)));
            }
        };
        auto responseFor = [&](const std::string& scope, const std::string& target,
                               const std::string& platform) {
            const J all = cfg.getAll();
            J resolved = scope == "global" ? all.value("dice", J::object())
                : scoped_settings::resolveSection(all, "dice", platform, scope == "account" ? target : "");
            if (!resolved.is_object()) resolved = J::object();
            J values = J::object(), sources = J::object();
            for (auto it = kDefaults.begin(); it != kDefaults.end(); ++it) {
                values[it.key()] = resolved.contains(it.key()) ? resolved[it.key()] : it.value();
                sources[it.key()] = scope == "global" ? "global" : scoped_settings::sourceFor(
                    all, "dice", it.key(), platform, scope == "account" ? target : "");
            }
            return J{{"values", values}, {"scope", scope}, {"target", target}, {"platform", platform},
                     {"overrides", scope == "global" ? J::object() : scoped_settings::rawSection(all, scope, target, "dice")},
                     {"sources", sources}, {"default_locale", cfg.get<std::string>("i18n/default_locale", "zh-Hans")}};
        };
        try {
            if (req->method() == drogon::Get) {
                auto [scope, target, platform] = normalizeScope(
                    req->getParameter("scope"), req->getParameter("target"), req->getParameter("platform"));
                if (scope != "global" && target.empty()) { jsonReply(fail("请选择适配器或账号"), std::move(cb)); return; }
                if (scope == "account" && platform.empty()) { jsonReply(fail("账号不存在"), std::move(cb)); return; }
                jsonReply(ok(responseFor(scope, target, platform)), std::move(cb));
            } else {
                auto j = J::parse(req->body());
                auto [scope, target, platform] = normalizeScope(j.value("scope", std::string("global")),
                    j.value("target", std::string()), j.value("platform", std::string()));
                if (scope != "global" && target.empty()) { jsonReply(fail("请选择适配器或账号"), std::move(cb)); return; }
                if (scope == "account" && platform.empty()) { jsonReply(fail("账号不存在"), std::move(cb)); return; }
                const J input = j.contains("values") && j["values"].is_object() ? j["values"] : j;
                J filtered = J::object();
                for (auto it = input.begin(); it != input.end(); ++it) {
                    if (!kDefaults.contains(it.key())) continue;
                    if (scope != "global" && (it.key() == "roll_stats_keep_days" || it.key() == "performance_keep_days"))
                        throw std::invalid_argument("Statistics retention is global");
                    if (!validateValue(it.key(), it.value())) { jsonReply(fail("无效的设置值: " + it.key()), std::move(cb)); return; }
                    filtered[it.key()] = it.value();
                }
                J clear = j.value("clear", J::array());
                // B：关键全局开关变更 → 通知骰主（仅在值真的变化时）。
                bool oldSilent  = cfg.get<bool>("dice/silent_global", false);
                if (scope == "global") {
                    for (auto it = filtered.begin(); it != filtered.end(); ++it) cfg.set<J>("dice/" + it.key(), it.value());
                } else {
                    J filteredClear = J::array();
                    if (clear.is_array()) for (const auto& key : clear)
                        if (key.is_string() && kDefaults.contains(key.get<std::string>())) filteredClear.push_back(key);
                    scoped_settings::setSection(cfg, scope, target, "dice", filtered, filteredClear);
                }
                cfg.save();
                bool newSilent  = cfg.get<bool>("dice/silent_global", false);
                if (scope == "global" && newSilent != oldSilent) {
                    ProcessingScope noticeScope(dice::notice::webContext(req, adapterMgr));
                    dice::notice::notify(cfg, adapterMgr, dice::notice::kImportant,
                        newSilent ? "\xe5\x85\xa8\xe5\xb1\x80\xe9\x9d\x99\xe9\xbb\x98\xe5\xb7\xb2\xe5\xbc\x80\xe5\x90\xaf\xef\xbc\x88\xe7\xbd\x91\xe9\xa1\xb5\xef\xbc\x89"
                                  : "\xe5\x85\xa8\xe5\xb1\x80\xe9\x9d\x99\xe9\xbb\x98\xe5\xb7\xb2\xe5\x85\xb3\xe9\x97\xad\xef\xbc\x88\xe7\xbd\x91\xe9\xa1\xb5\xef\xbc\x89", "", "", "global");
                }
                if (filtered.contains("message_format") || (clear.is_array() && std::find(clear.begin(), clear.end(), "message_format") != clear.end()))
                    refreshMessageFormats();
                jsonReply(ok(responseFor(scope, target, platform)), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // Random sources apply to the whole instance.
    app.registerHandler("/api/system/random-source", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                const auto body = J::parse(req->body());
                const auto value = body.at("source").get<std::string>();
                if (!secure_random::validSourceName(value)) throw std::invalid_argument("Invalid random source");
                if (value == "hardware" && !secure_random::hardwareAvailable())
                    throw std::invalid_argument("This CPU does not provide RDSEED; keep the system source");
                if (!cfg.setAndSave("dice/random_source", value))
                    throw std::runtime_error("Failed to save random source; previous setting retained");
                secure_random::setSource(secure_random::parseSource(value));
            }
            const auto saved = cfg.get<std::string>("dice/random_source", "system");
            const auto health = secure_random::status();
            jsonReply(ok(J{{"source", secure_random::validSourceName(saved) ? saved : std::string("system")},
                           {"active", secure_random::providerName(health.active)},
                           {"fallbacks", health.fallbacks},
                           {"hardware_available", secure_random::hardwareAvailable()}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ── 指令前缀 ───────────────────────────────────────────────
    app.registerHandler("/api/system/prefixes", [&cfg](Req req, CB&& cb) {
        static const std::vector<std::string> kDefault = {".", "\xe3\x80\x82", "!", "\xef\xbc\x81", "/"};
        try {
            if (req->method() == drogon::Get) {
                J all = cfg.getAll();
                J arr = J::array();
                if (all.contains("dice") && all["dice"].contains("command_prefixes") &&
                    all["dice"]["command_prefixes"].is_array())
                    for (auto& e : all["dice"]["command_prefixes"])
                        if (e.is_string() && !e.get<std::string>().empty()) arr.push_back(e);
                if (arr.empty()) for (auto& d : kDefault) arr.push_back(d);
                jsonReply(ok(J{{"prefixes", arr}}), std::move(cb));
            } else {
                auto j = J::parse(req->body());
                J arr = J::array();
                if (j.contains("prefixes") && j["prefixes"].is_array())
                    for (auto& e : j["prefixes"])
                        if (e.is_string() && !e.get<std::string>().empty()) arr.push_back(e);
                if (arr.empty()) { jsonReply(fail("至少需要一个前缀"), std::move(cb)); return; }
                cfg.set<J>("dice/command_prefixes", arr);
                cfg.save();
                jsonReply(ok(J{{"prefixes", arr}}), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ── Group management helpers (moved above handlers that use them) ──
    static auto gsGet = [](decltype(st) s, const std::string& plat, const std::string& gid,
                           const std::string& key) -> std::string {
        auto rows = s->template get_all<GroupSettingRow>(
            orm::where(orm::c(&GroupSettingRow::platform) == plat
                and orm::c(&GroupSettingRow::groupId) == gid
                and orm::c(&GroupSettingRow::key) == key));
        return rows.empty() ? std::string() : rows.front().value;
    };
    static auto gsSet = [](decltype(st) s, const std::string& plat, const std::string& gid,
                           const std::string& key, const std::string& val) {
        auto rows = s->template get_all<GroupSettingRow>(
            orm::where(orm::c(&GroupSettingRow::platform) == plat
                and orm::c(&GroupSettingRow::groupId) == gid
                and orm::c(&GroupSettingRow::key) == key));
        if (rows.empty()) { GroupSettingRow r; r.platform=plat; r.groupId=gid; r.key=key; r.value=val; s->insert(r); }
        else { auto r = rows.front(); r.value = val; s->update(r); }
    };
    static auto agsSet = [](decltype(st) s, const std::string& adapterId,
                            const std::string& plat, const std::string& gid,
                            const std::string& endpointId, const std::string& key,
                            const std::string& val) {
        setAccountGroupSetting(*s, adapterId, plat, gid, endpointId, key, val);
    };

    // ── 日志站配置：API 地址（可自建）+ 上传协议（seal=海豹V1默认 / legacy=旧多段txt）──
    app.registerHandler("/api/system/logsite", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Get) {
                jsonReply(ok(J{
                    {"url", logsvc::uploadUrl(cfg)},
                    {"format", logsvc::uploadFormat(cfg)},
                    {"official", std::string(logsvc::kOfficialLogsite)},
                }), std::move(cb));
            } else {
                auto j = J::parse(req->body());
                if (j.contains("url")) {
                    std::string u = j["url"].is_string() ? j["url"].get<std::string>() : std::string();
                    cfg.set<std::string>("dice/logsite_url", u);   // 空串=恢复官方默认
                }
                if (j.contains("format")) {
                    std::string f = j["format"].is_string() ? j["format"].get<std::string>() : std::string("dicenext");
                    if (f != "seal" && f != "seal_v105" && f != "dicenext" && f != "legacy") { jsonReply(fail("invalid format"), std::move(cb)); return; }
                    cfg.set<std::string>("dice/logsite_format", f);
                }
                cfg.save();
                jsonReply(ok(J{{"url", logsvc::uploadUrl(cfg)}, {"format", logsvc::uploadFormat(cfg)},
                              {"official", std::string(logsvc::kOfficialLogsite)}}), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ── 心跳上报（heart.dice.zone）：全局调度配置 + 各适配器最近状态。
    // API Key 属于适配器，在 /api/adapters 中配置。
    app.registerHandler("/api/system/heartbeat", [&cfg](Req req, CB&& cb) {
        try {
            auto& hs = dice::heart::HeartService::instance();
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                if (j.contains("enabled") && j["enabled"].is_boolean())
                    cfg.set<bool>("dice/heart_enabled", j["enabled"].get<bool>());
                if (j.contains("url")) {
                    std::string u = j["url"].is_string() ? j["url"].get<std::string>() : std::string();
                    if (u.empty()) u = dice::heart::kOfficialHeartUrl;   // 空串=恢复官方默认
                    cfg.set<std::string>("dice/heart_url", u);
                }
                if (j.contains("public_show") && j["public_show"].is_boolean())
                    cfg.set<bool>("dice/heart_public_show", j["public_show"].get<bool>());
                auto trimmed = [](std::string value) {
                    const auto first = value.find_first_not_of(" \t\r\n");
                    if (first == std::string::npos) return std::string();
                    const auto last = value.find_last_not_of(" \t\r\n");
                    return value.substr(first, last - first + 1);
                };
                if (j.contains("master_qq")) {
                    if (!j["master_qq"].is_string()) throw std::runtime_error("骰主 QQ 必须是文本");
                    std::string qq = trimmed(j["master_qq"].get<std::string>());
                    if (qq.size() > 20 || (!qq.empty() && !std::all_of(qq.begin(), qq.end(), [](char ch) { return ch >= '0' && ch <= '9'; })))
                        throw std::runtime_error("骰主 QQ 只能包含数字且不能超过 20 位");
                    cfg.set<std::string>("dice/heart_master_qq", qq);
                }
                if (j.contains("master_nickname")) {
                    if (!j["master_nickname"].is_string()) throw std::runtime_error("骰主昵称必须是文本");
                    std::string nickname = trimmed(j["master_nickname"].get<std::string>());
                    if (nickname.size() > 128) throw std::runtime_error("骰主昵称不能超过 128 字节");
                    cfg.set<std::string>("dice/heart_master_nickname", nickname);
                }
                if (j.contains("interval") && j["interval"].is_number()) {
                    int v = j["interval"].get<int>();
                    if (v < 180) v = 180;
                    if (v > 480) v = 480;   // 服务端 600s 判离线，留巡检余量避免在线状态抖动
                    cfg.set<int>("dice/heart_interval", v);
                }
                cfg.save();
            }
            J st = hs.lastState();
            J master = hs.masterIdentityState();
            const auto settings = dice::heart::reportingSettings(cfg);
            jsonReply(ok(J{
                {"enabled", settings.enabled},
                {"automatic", settings.automatic},
                {"url", hs.url()},
                {"configured_adapters", settings.keys.size()},
                {"public_show", cfg.get<bool>("dice/heart_public_show", true)},
                {"master_qq", cfg.get<std::string>("dice/heart_master_qq", std::string())},
                {"master_nickname", cfg.get<std::string>("dice/heart_master_nickname", std::string())},
                {"effective_master_qq", master.value("master_id", std::string())},
                {"effective_master_nickname", master.value("master_nickname", std::string())},
                {"master_source", master.value("source", std::string("none"))},
                {"interval", hs.interval()},
                {"last_status", st.value("last_status", "unknown")},
                {"last_report_at", st.value("last_report_at", "")},
                {"last_error", st.value("last_error", "")},
            }), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 立即按当前状态发一次心跳（分离线程做完再回调，模式同日志站上传）。
    app.registerHandler("/api/system/heartbeat/test", [](Req, CB&& cb) {
        std::thread([cb = std::move(cb)]() mutable {
            std::pair<int, std::string> r{0, ""};
            try { r = dice::heart::HeartService::instance().testReport(); } catch (...) {}
            drogon::app().getLoop()->queueInLoop([cb = std::move(cb), r]() mutable {
                if (r.first == 200) jsonReply(ok(J{{"http", r.first}, {"body", r.second}}), std::move(cb));
                else jsonReply(fail(r.first == 0
                    ? (r.second.empty() ? std::string("\xe7\xbd\x91\xe7\xbb\x9c\xe8\xaf\xb7\xe6\xb1\x82\xe5\xa4\xb1\xe8\xb4\xa5") : r.second)
                    : ("HTTP " + std::to_string(r.first) + ": " + r.second)), std::move(cb));
            });
        }).detach();
    }, {drogon::Post});

    // ── 云黑名单（cloudban.dice.zone）：配置 + 最近同步状态 ────
    app.registerHandler("/api/system/cloudban", [&cfg](Req req, CB&& cb) {
        try {
            auto& cs = dice::cloudban::CloudbanService::instance();
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                if (j.contains("enabled") && j["enabled"].is_boolean())
                    cfg.set<bool>("dice/cloudban_enabled", j["enabled"].get<bool>());
                // 换服务器或调低危险门槛都会让旧的增量游标失效（新站/低危记录 updated_at 早于游标而漏拉）
                // → 这两种情况清空游标，下轮触发一次全量重拉。
                bool resetCursor = false;
                if (j.contains("url")) {
                    std::string u = j["url"].is_string() ? j["url"].get<std::string>() : std::string();
                    if (u.empty()) u = dice::cloudban::kOfficialCloudbanUrl;   // 空串=恢复官方默认
                    if (u != cfg.get<std::string>("dice/cloudban_url", std::string(dice::cloudban::kOfficialCloudbanUrl)))
                        resetCursor = true;
                    cfg.set<std::string>("dice/cloudban_url", u);
                }
                if (j.contains("token") && j["token"].is_string()) {
                    std::string t = j["token"].get<std::string>();
                    if (!t.empty()) cfg.set<std::string>("dice/cloudban_token", t);   // 空=不改（回落 heart_token）
                }
                if (j.contains("share") && j["share"].is_boolean())
                    cfg.set<bool>("dice/cloudban_share", j["share"].get<bool>());
                if (j.contains("min_danger") && j["min_danger"].is_number()) {
                    int v = j["min_danger"].get<int>();
                    if (v < 1) v = 1;
                    if (v > 3) v = 3;
                    if (v < cfg.get<int>("dice/cloudban_min_danger", 2)) resetCursor = true;   // 降门槛需重拉
                    cfg.set<int>("dice/cloudban_min_danger", v);
                }
                if (j.contains("sync_interval") && j["sync_interval"].is_number()) {
                    int v = j["sync_interval"].get<int>();
                    if (v < 600) v = 600;
                    cfg.set<int>("dice/cloudban_sync_interval", v);
                }
                if (resetCursor) cfg.set<std::string>("dice/cloudban_cursor", std::string());
                cfg.save();
            }
            std::string tok = cs.token();   // 实际生效 token（可能回落 heart_token），尾号据此取
            J st = cs.lastState();
            jsonReply(ok(J{
                {"enabled", cfg.get<bool>("dice/cloudban_enabled", false)},
                {"url", cs.url()},
                {"token_set", !tok.empty()},
                {"token_tail", tok.size() > 4 ? tok.substr(tok.size() - 4) : std::string()},
                {"share", cfg.get<bool>("dice/cloudban_share", true)},
                {"min_danger", cs.minDanger()},
                {"sync_interval", cs.syncInterval()},
                {"cursor", cfg.get<std::string>("dice/cloudban_cursor", std::string())},
                {"last_sync_at", st.value("last_sync_at", "")},
                {"last_sync_added", st.value("last_sync_added", 0)},
                {"last_sync_removed", st.value("last_sync_removed", 0)},
                {"last_error", st.value("last_error", "")},
            }), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // 手动触发一轮云黑同步（分离线程做完再回调 {added, removed}）。
    app.registerHandler("/api/system/cloudban/sync", [](Req, CB&& cb) {
        std::thread([cb = std::move(cb)]() mutable {
            dice::cloudban::SyncResult r;
            try { r = dice::cloudban::CloudbanService::instance().syncNow(true); } catch (...) {}
            drogon::app().getLoop()->queueInLoop([cb = std::move(cb), r]() mutable {
                if (r.ok) jsonReply(ok(J{{"added", r.added}, {"removed", r.removed}}), std::move(cb));
                else jsonReply(fail(r.error.empty() ? std::string("\xe5\x90\x8c\xe6\xad\xa5\xe5\xa4\xb1\xe8\xb4\xa5") : r.error), std::move(cb));
            });
        }).detach();
    }, {drogon::Post});

    // ── 骰子表达式引擎链 ────────────────────────────────────────
    // 全局 < 适配器类型 < 具体账号；只有“不支持该语法”才会继续下一个引擎。
    app.registerHandler("/api/system/expression-engine", [&cfg, st](Req req, CB&& cb) {
        try {
            static const std::set<std::string> kModes = {
                "enhanced", "compatible", "original", "custom"
            };
            static const std::array<std::string, 3> kEngines = {
                "dicenext", "onedice", "dicescript"
            };
            auto platformForAccount = [&](const std::string& id) -> std::string {
                int aid = 0;
                try { aid = std::stoi(id); } catch (...) { return {}; }
                auto row = st->get_pointer<AdapterRow>(aid);
                if (!row) return {};
                if (row->type == static_cast<int>(AdapterType::kQQOfficial)) return "qq_official";
                if (row->type == static_cast<int>(AdapterType::kDiscord)) return "discord";
                if (row->type == static_cast<int>(AdapterType::kKook)) return "kook";
                if (row->type == static_cast<int>(AdapterType::kMilky)) return "milky";
                return "onebot_v11";
            };
            auto scopeInfo = [&](const J& input) {
                std::string scope = input.value("scope", std::string("global"));
                std::string target = input.value("target", std::string());
                std::string platform = input.value("platform", std::string());
                if (scope != "adapter" && scope != "account") scope = "global";
                if (scope == "adapter") platform = target;
                if (scope == "account") {
                    const std::string actual = platformForAccount(target);
                    if (!actual.empty()) platform = actual;
                }
                return std::tuple<std::string, std::string, std::string>{scope, target, platform};
            };
            auto normalizedOrder = [&](const J& value) {
                J out = J::array();
                std::set<std::string> seen;
                if (value.is_array()) for (const auto& item : value) {
                    if (!item.is_string()) continue;
                    const std::string id = item.get<std::string>();
                    if (std::find(kEngines.begin(), kEngines.end(), id) == kEngines.end()) continue;
                    if (seen.insert(id).second) out.push_back(id);
                }
                if (out.empty()) for (const auto& id : kEngines) out.push_back(id);
                return out;
            };
            auto effectiveOrder = [&](const std::string& mode, const J& custom) {
                if (mode == "original") return J::array({"dicenext"});
                if (mode == "compatible") return J::array({"dicenext", "onedice"});
                if (mode == "custom") return normalizedOrder(custom);
                return J::array({"dicenext", "onedice", "dicescript"});
            };
            auto responseFor = [&](const std::string& scope, const std::string& target,
                                   const std::string& platform) {
                const J all = cfg.getAll();
                J resolved;
                if (scope == "adapter") resolved = scoped_settings::resolveSection(all, "dice", platform, "");
                else if (scope == "account") resolved = scoped_settings::resolveSection(all, "dice", platform, target);
                else resolved = all.value("dice", J::object());
                if (!resolved.is_object()) resolved = J::object();
                std::string mode = resolved.value("expression_mode", std::string("enhanced"));
                if (!kModes.count(mode)) mode = "enhanced";
                J custom = normalizedOrder(resolved.value("expression_order", J::array()));
                J sources = J::object();
                for (const std::string key : {"expression_mode", "expression_order"}) {
                    sources[key] = scope == "global" ? "global" : scoped_settings::sourceFor(
                        all, "dice", key, platform, scope == "account" ? target : "");
                }
                return J{
                    {"mode", mode},
                    {"order", custom},
                    {"effective_order", effectiveOrder(mode, custom)},
                    {"scope", scope}, {"target", target}, {"platform", platform},
                    {"overrides", scope == "global" ? J::object() : scoped_settings::rawSection(all, scope, target, "dice")},
                    {"sources", sources},
                    {"engines", J::array({
                        J{{"id", "dicenext"}, {"available", true}},
                        J{{"id", "onedice"}, {"available", true}},
                        J{{"id", "dicescript"}, {"available", true}}
                    })}
                };
            };

            J selector = J::object();
            if (req->method() == drogon::Get) {
                selector["scope"] = req->getParameter("scope");
                selector["target"] = req->getParameter("target");
                selector["platform"] = req->getParameter("platform");
                auto [scope, target, platform] = scopeInfo(selector);
                if (scope != "global" && target.empty()) { jsonReply(fail("请选择适配器或账号"), std::move(cb)); return; }
                if (scope == "account" && platform.empty()) { jsonReply(fail("账号不存在"), std::move(cb)); return; }
                jsonReply(ok(responseFor(scope, target, platform)), std::move(cb));
                return;
            }

            const J input = J::parse(req->body());
            auto [scope, target, platform] = scopeInfo(input);
            if (scope != "global" && target.empty()) { jsonReply(fail("请选择适配器或账号"), std::move(cb)); return; }
            if (scope == "account" && platform.empty()) { jsonReply(fail("账号不存在"), std::move(cb)); return; }
            const J values = input.contains("values") && input["values"].is_object() ? input["values"] : input;
            const J clear = input.value("clear", J::array());
            J filtered = J::object();
            if (values.contains("expression_mode")) {
                if (!values["expression_mode"].is_string() || !kModes.count(values["expression_mode"].get<std::string>())) {
                    jsonReply(fail("无效的表达式模式"), std::move(cb)); return;
                }
                filtered["expression_mode"] = values["expression_mode"];
            }
            if (values.contains("expression_order")) {
                const J& rawOrder = values["expression_order"];
                if (!rawOrder.is_array() || rawOrder.empty()) {
                    jsonReply(fail("自定义模式至少需要一个引擎"), std::move(cb)); return;
                }
                std::set<std::string> seen;
                for (const auto& item : rawOrder) {
                    if (!item.is_string()) {
                        jsonReply(fail("表达式引擎标识必须是字符串"), std::move(cb)); return;
                    }
                    const std::string id = item.get<std::string>();
                    if (std::find(kEngines.begin(), kEngines.end(), id) == kEngines.end()) {
                        jsonReply(fail("未知的表达式引擎: " + id), std::move(cb)); return;
                    }
                    if (!seen.insert(id).second) {
                        jsonReply(fail("表达式引擎顺序不能包含重复项"), std::move(cb)); return;
                    }
                }
                filtered["expression_order"] = normalizedOrder(rawOrder);
            }
            if (scope == "global") {
                if (filtered.contains("expression_mode")) cfg.set<std::string>("dice/expression_mode", filtered["expression_mode"].get<std::string>());
                if (filtered.contains("expression_order")) cfg.set<J>("dice/expression_order", filtered["expression_order"]);
            } else {
                J filteredClear = J::array();
                if (clear.is_array()) for (const auto& key : clear)
                    if (key == "expression_mode" || key == "expression_order") filteredClear.push_back(key);
                scoped_settings::setSection(cfg, scope, target, "dice", filtered, filteredClear);
            }
            cfg.save();
            jsonReply(ok(responseFor(scope, target, platform)), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ── 好友/加群邀请 审批策略 ─────────────────────────────────
    app.registerHandler("/api/system/events", [&cfg, &i18n, st](Req req, CB&& cb) {
        try {
            static const std::set<std::string> kFriend = {"manual", "all", "keyword", "whitelist", "group_used", "nonblacklist", "reject"};
            static const std::set<std::string> kGroup  = {"manual", "all", "whitelist", "ignore", "reject"};
            static const std::set<std::string> kScopedKeys = {
                "friend_policy", "friend_keyword", "group_invite_policy",
                "group_license_command", "group_license_inviter", "group_license_admin",
                "group_invite_reject_blacklist", "group_invite_reject_nonfriend",
                "group_name_keyword_leave", "poke", "poke_command", "poke_enabled", "poke_reply",
                "welcome_min_delay", "welcome_min_cooldown"
            };
            auto platformForAccount = [&](const std::string& id) -> std::string {
                int aid = 0;
                try { aid = std::stoi(id); } catch (...) { return {}; }
                auto row = st->get_pointer<AdapterRow>(aid);
                if (!row) return {};
                if (row->type == static_cast<int>(AdapterType::kQQOfficial)) return "qq_official";
                if (row->type == static_cast<int>(AdapterType::kDiscord)) return "discord";
                if (row->type == static_cast<int>(AdapterType::kKook)) return "kook";
                if (row->type == static_cast<int>(AdapterType::kMilky)) return "milky";
                return "onebot_v11";
            };
            auto scopeInfo = [&](const J& input) {
                std::string scope = input.value("scope", std::string("global"));
                std::string target = input.value("target", std::string());
                std::string platform = input.value("platform", std::string());
                if (scope != "adapter" && scope != "account") scope = "global";
                if (scope == "adapter") platform = target;
                if (scope == "account") {
                    const std::string actual = platformForAccount(target);
                    if (!actual.empty()) platform = actual;
                }
                return std::tuple<std::string, std::string, std::string>{scope, target, platform};
            };
            auto responseFor = [&](const std::string& scope, const std::string& target,
                                   const std::string& platform) {
                const J all = cfg.getAll();
                J ev;
                if (scope == "adapter")
                    ev = poke_reply::resolveEvents(all, platform, "");
                else if (scope == "account")
                    ev = poke_reply::resolveEvents(all, platform, target);
                else
                    ev = all.value("events", J::object());
                if (!ev.is_object()) ev = J::object();

                std::string fp = ev.value("friend_policy", std::string());
                if (fp.empty()) fp = ev.value("auto_approve_friend", false)
                    ? (ev.value("friend_keyword", std::string()).empty() ? "all" : "keyword") : "manual";
                std::string gp = ev.value("group_invite_policy", std::string());
                if (gp.empty()) gp = ev.value("auto_approve_group", false) ? "all" : "manual";

                J sources = J::object();
                for (const auto& key : kScopedKeys) {
                    if (scope == "global") sources[key] = "global";
                    else sources[key] = scoped_settings::sourceFor(
                        all, "events", key, platform, scope == "account" ? target : "");
                }
                return J{
                    {"friend_policy", fp},
                    {"friend_keyword", ev.value("friend_keyword", std::string())},
                    {"group_invite_policy", gp},
                    {"group_license_command", ev.value("group_license_command", false)},
                    {"group_license_inviter", ev.value("group_license_inviter", false)},
                    {"group_license_admin", ev.value("group_license_admin", false)},
                    {"group_invite_reject_blacklist", ev.value("group_invite_reject_blacklist", true)},
                    {"group_invite_reject_nonfriend", ev.value("group_invite_reject_nonfriend", false)},
                    {"group_name_keyword_leave", ev.value("group_name_keyword_leave", std::string())},
                    {"poke", ev.value("poke", std::string())},
                    {"poke_command", ev.value("poke_command", std::string())},
                    {"poke_enabled", ev.value("poke_enabled", true)},
                    {"poke_reply", ev.value("poke_reply", J())},
                    {"poke_default", i18n.tr(localeFromString(req->getParameter("lang")), "event.poke")},
                    {"welcome_min_delay", ev.value("welcome_min_delay", 0)},
                    {"welcome_min_cooldown", ev.value("welcome_min_cooldown", 0)},
                    {"scope", scope}, {"target", target}, {"platform", platform},
                    {"overrides", scoped_settings::rawSection(all, scope, target, "events")},
                    {"sources", sources}
                };
            };

            J selector = J::object();
            if (req->method() == drogon::Get) {
                selector["scope"] = req->getParameter("scope");
                selector["target"] = req->getParameter("target");
                selector["platform"] = req->getParameter("platform");
                auto [scope, target, platform] = scopeInfo(selector);
                if (scope != "global" && target.empty()) {
                    jsonReply(fail("请选择适配器或账号"), std::move(cb)); return;
                }
                if (scope == "account" && platform.empty()) {
                    jsonReply(fail("账号不存在"), std::move(cb)); return;
                }
                jsonReply(ok(responseFor(scope, target, platform)), std::move(cb));
            } else {
                auto j = J::parse(req->body());
                auto [scope, target, platform] = scopeInfo(j);
                if (scope != "global" && target.empty()) {
                    jsonReply(fail("请选择适配器或账号"), std::move(cb)); return;
                }
                if (scope == "account" && platform.empty()) {
                    jsonReply(fail("账号不存在"), std::move(cb)); return;
                }
                J values = j.contains("values") && j["values"].is_object() ? j["values"] : j;
                J clear = j.value("clear", J::array());

                if (values.contains("poke_reply")) {
                    if (!values["poke_reply"].is_object()) { jsonReply(fail("poke_reply must be an object"), std::move(cb)); return; }
                    auto rule = reply_definition::replyRuleFromJson(values["poke_reply"]);
                    if (auto error = reply_definition::replyRuleValidate(rule, true); !error.empty()) {
                        jsonReply(fail(error), std::move(cb)); return;
                    }
                    // Preserve mapped-command compatibility without treating it
                    // as a text trigger. New replies have one unique poke trigger.
                    if (values["poke_reply"].contains("command") && !values["poke_reply"]["command"].is_string()) {
                        jsonReply(fail("poke command must be text"), std::move(cb)); return;
                    }
                }

                for (const char* key : {"group_license_command", "group_license_inviter", "group_license_admin"})
                    if (values.contains(key) && !values[key].is_boolean()) { jsonReply(fail("群许可选项必须是布尔值"), std::move(cb)); return; }
                if (values.contains("friend_policy")) {
                    std::string v = values["friend_policy"].get<std::string>();
                    if (!kFriend.count(v)) { jsonReply(fail("无效的好友策略"), std::move(cb)); return; }
                }
                if (values.contains("group_invite_policy")) {
                    std::string v = values["group_invite_policy"].get<std::string>();
                    if (!kGroup.count(v)) { jsonReply(fail("无效的群邀请策略"), std::move(cb)); return; }
                }
                if (values.contains("welcome_min_delay") &&
                    (!values["welcome_min_delay"].is_number_integer() || values["welcome_min_delay"].get<int>() < 0 || values["welcome_min_delay"].get<int>() > 300)) {
                    jsonReply(fail("入群欢迎最低延迟必须为 0-300 秒"), std::move(cb)); return;
                }
                if (values.contains("welcome_min_cooldown") &&
                    (!values["welcome_min_cooldown"].is_number_integer() || values["welcome_min_cooldown"].get<int>() < 0 || values["welcome_min_cooldown"].get<int>() > 3600)) {
                    jsonReply(fail("入群欢迎最低冷却必须为 0-3600 秒"), std::move(cb)); return;
                }

                if (scope == "global") {
                    for (const auto& key : kScopedKeys) {
                        if (!values.contains(key)) continue;
                        if (values[key].is_boolean()) cfg.set<bool>("events/" + key, values[key].get<bool>());
                        else if (values[key].is_string()) cfg.set<std::string>("events/" + key, values[key].get<std::string>());
                        else if (key == "poke_reply") cfg.set<J>("events/" + key, values[key]);
                    }
                    if (values.contains("welcome_min_delay") && values["welcome_min_delay"].is_number()) {
                        int newMin = values["welcome_min_delay"].get<int>();
                        int oldMin = cfg.get<int>("events/welcome_min_delay", 0);
                        cfg.set<int>("events/welcome_min_delay", newMin);
                        if (newMin > oldMin) {
                            for (auto& row : st->get_all<GroupSettingRow>(
                                orm::where(orm::c(&GroupSettingRow::key) == std::string("welcome_delay")))) {
                                int cur = 0; try { cur = std::stoi(row.value); } catch (...) {}
                                if (cur < newMin) gsSet(st, row.platform, row.groupId, "welcome_delay", std::to_string(newMin));
                            }
                        }
                    }
                    if (values.contains("welcome_min_cooldown") && values["welcome_min_cooldown"].is_number()) {
                        int newMin = values["welcome_min_cooldown"].get<int>();
                        int oldMin = cfg.get<int>("events/welcome_min_cooldown", 0);
                        cfg.set<int>("events/welcome_min_cooldown", newMin);
                        if (newMin > oldMin) {
                            for (auto& row : st->get_all<GroupSettingRow>(
                                orm::where(orm::c(&GroupSettingRow::key) == std::string("welcome_cooldown")))) {
                                int cur = 0; try { cur = std::stoi(row.value); } catch (...) {}
                                if (cur < newMin) gsSet(st, row.platform, row.groupId, "welcome_cooldown", std::to_string(newMin));
                            }
                        }
                    }
                } else {
                    J filtered = J::object();
                    for (const auto& key : kScopedKeys)
                        if (values.contains(key)) filtered[key] = values[key];
                    J filteredClear = J::array();
                    if (clear.is_array()) {
                        for (const auto& key : clear)
                            if (key.is_string() && kScopedKeys.count(key.get<std::string>()))
                                filteredClear.push_back(key);
                    }
                    scoped_settings::setSection(cfg, scope, target, "events", filtered, filteredClear);
                }
                cfg.save();
                jsonReply(ok(responseFor(scope, target, platform)), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ── 规则包管理（P2：导入/查看/删除，热重载）──────────────────
    auto rulePackToJson = [](const CommandRouter::RulePack& p) {
        J keys = J::array(); for (auto& k : p.setKeys) keys.push_back(k);
        // 卡片：自定义指令 / 别名 / 屏蔽 三类指令，供前端像插件一样展示。
        J custom = J::array(); for (auto& [k, v] : p.customCmds) custom.push_back(k);
        J alias = J::array(); for (auto& [k, v] : p.cmdAlias) alias.push_back(J{{"from", k}, {"to", v}});
        J disable = J::array(); for (auto& d : p.disableCmds) disable.push_back(d);
        return J{{"name", p.name}, {"fullName", p.fullName}, {"version", p.version},
                 {"author", p.author}, {"file", p.file}, {"diceSides", p.diceSides}, {"setKeys", keys},
                 {"mechanics",p.mechanics}, {"options",p.nativeOptions},
                 {"aliasGroups", p.aliasGroups}, {"computedCount", p.computedCount},
                 {"manualCount", p.manualCount}, {"enabled", p.enabled},
                 {"customCmds", custom}, {"cmdAlias", alias}, {"disableCmds", disable},
                 {"helpCount", (int)p.helpEntries.size()},
                 {"ownerBundle", p.ownerBundle}, {"ownerBundleFolder", p.ownerBundleFolder},
                 {"builtin", CommandRouter::isBuiltinRulePack(p.file)}};   // 内置(coc7/dnd)不可删
    };
    app.registerHandler("/api/rules", [rulePackToJson](Req, CB&& cb) {
        J arr = J::array();
        {
            std::shared_lock<std::shared_mutex> lk(rulesLock());
            for (auto& p : CommandRouter::rulePacks()) arr.push_back(rulePackToJson(p));
        }
        jsonReply(ok(J{{"packs", arr}}), std::move(cb));
    }, {drogon::Get});

    // Keep the paged library and source counters on one catalog. Historical
    // help.topic overrides stay in their original locale/format, not lossy files.
    auto helpCatalog = [&i18n, &jsMod, &luaMod](Locale loc, bool management) {
        HelpCatalog catalog(management);
        for (const auto& text : i18n.helpTemplates(loc, !management)) {
            HelpDocumentEntry entry;
            entry.key = text.key.substr(11); entry.content = management ? text.value : i18n.tr(loc, text.key);
            entry.source = text.builtin ? "builtin" : "custom";
            entry.i18nKey = text.key; entry.locale = localeToString(text.locale);
            entry.format = contentFormatName(text.format);
            entry.editable = true; entry.customized = text.customized;
            catalog.add(std::move(entry));
        }
        { std::shared_lock<std::shared_mutex> lk(rulesLock());
          for (const auto& p : CommandRouter::rulePacks()) if (p.enabled)
            for (const auto& [k, c] : p.helpEntries) catalog.add({k, c, "rule:" + p.name}); }
        for (const auto& ch : jsMod.commandHelps()) catalog.add({ch.name, ch.help, "plugin:" + ch.plugin});
        for (const auto& h : luaMod.helpEntries()) catalog.add({h.topic, h.text, "lua:" + h.mod});
        { std::shared_lock<std::shared_mutex> lk(CommandRouter::helpLock());
          for (const auto& [k, c] : CommandRouter::helpFiles()) {
              HelpDocumentEntry entry{k, c, "file:" + k}; entry.editable = true;
              catalog.add(std::move(entry));
          } }
        { std::shared_lock<std::shared_mutex> lk(CommandRouter::helpDocLock());
          for (const auto& h : CommandRouter::helpDocs()) {
              HelpDocumentEntry entry{h.topic, h.content, "helpdoc:" + h.pack};
              entry.kind = h.rulePack.empty() ? "helpdoc" : "rule";
              catalog.add(std::move(entry));
          } }
        return catalog;
    };
    app.registerHandler("/api/help", [helpCatalog](Req req, CB&& cb) {
        std::string lang = req->getParameter("lang");
        if (lang.empty()) lang = "zh-Hans";
        Locale loc = localeFromString(lang);
        // Search/category/source filters apply before server-side pagination.
        int page = 1, size = 50;
        try { if (!req->getParameter("page").empty()) { int v = std::stoi(req->getParameter("page")); page = v < 1 ? 1 : v; } } catch (...) {}
        try { if (!req->getParameter("size").empty()) { int v = std::stoi(req->getParameter("size")); size = v < 1 ? 1 : (v > 200 ? 200 : v); } } catch (...) {}

        const bool management = req->getParameter("management") == "1";
        const auto catalog = helpCatalog(loc, management);
        const auto filtered = catalog.select(req->getParameter("q"), req->getParameter("kind"), req->getParameter("source"));
        const size_t total = filtered.size();
        const size_t start = size_t(page - 1) * size_t(size);
        J arr = J::array();
        for (size_t i = start; i < start + size_t(size) && i < total; ++i) {
            const auto& e = *filtered[i];
            J o{{"key", e.key}, {"content", e.content}, {"source", e.source}, {"kind", HelpCatalog::kindOf(e)},
                {"editable", e.editable}, {"customized", e.customized}, {"format", e.format}};
            if (management) o["shadowed"] = e.shadowed;
            if (!e.i18nKey.empty()) {
                o["i18nKey"] = e.i18nKey;
                // Editing/deleting inherited text targets its displayed locale,
                // not the browser's language. The management UI shows this locale.
                o["locale"] = e.locale;
                o["contentLocale"] = e.locale;
            }
            arr.push_back(std::move(o));
        }
        jsonReply(ok(J{{"entries", arr}, {"total", total}, {"page", page}, {"size", size}}), std::move(cb));
    }, {drogon::Get});

    // 帮助文档「按来源分组」视图：每个规则/插件/文件一组 + 条目数（前端展开看全部条目）。
    app.registerHandler("/api/help/groups", [helpCatalog](Req req, CB&& cb) {
        std::string lang = req->getParameter("lang"); if (lang.empty()) lang = "zh-Hans";
        Locale loc = localeFromString(lang);
        const bool management = req->getParameter("management") == "1";
        const auto catalog = helpCatalog(loc, management);
        const auto all = catalog.select(req->getParameter("q"), req->getParameter("kind"));
        std::vector<std::pair<std::string, int>> groups;   // 保持首见顺序（builtin→rule→plugin→lua→file→helpdoc）
        std::unordered_map<std::string, size_t> idx;
        std::unordered_map<std::string, std::string> sourceKinds;
        int total = 0;
        for (const auto* entry : all) {
            const auto& e = *entry;
            sourceKinds[e.source] = HelpCatalog::kindOf(e);
            ++total;
            auto it = idx.find(e.source);
            if (it == idx.end()) { idx[e.source] = groups.size(); groups.push_back({e.source, 1}); }
            else ++groups[it->second].second;
        }
        J arr = J::array();
        for (auto& [src, cnt] : groups) arr.push_back(J{{"source", src}, {"kind", sourceKinds[src]}, {"count", cnt}});
        jsonReply(ok(J{{"groups", arr}, {"total", total}, {"groupCount", (int)groups.size()}}), std::move(cb));
    }, {drogon::Get});

    // 帮助文档文件管理（data/help/*.md，第四源；与插件无关的通用文档）。
    app.registerHandler("/api/help/files", [](Req, CB&& cb) {
        J arr = J::array(); namespace fs = std::filesystem; std::error_code ec;
        if (fs::is_directory("data/help", ec))
            for (auto& e : fs::directory_iterator("data/help", ec)) {
                if (ec || !e.is_regular_file()) continue;
                std::string fn = dnx_u8str(e.path().filename());
                if (fn.size() <= 3 || fn.substr(fn.size() - 3) != ".md") continue;
                arr.push_back(J{{"name", dnx_u8str(e.path().stem())},
                               {"size", (long)fs::file_size(e.path(), ec)}});
            }
        jsonReply(ok(J{{"files", arr}}), std::move(cb));
    }, {drogon::Get});
    app.registerHandler("/api/help/file", [](Req req, CB&& cb) {
        std::string name = baseName(req->getParameter("name"));
        if (name.empty()) { jsonReply(fail("name required"), std::move(cb)); return; }
        std::filesystem::path p = std::filesystem::path("data/help") / (name + ".md");
        std::error_code ec;
        if (!std::filesystem::exists(p, ec)) { jsonReply(fail("not found"), std::move(cb)); return; }
        std::ifstream f(p, std::ios::binary);
        std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        jsonReply(ok(J{{"name", name}, {"content", body}}), std::move(cb));
    }, {drogon::Get});
    app.registerHandler("/api/help/file", [](Req req, CB&& cb) {
        try {
            auto j = json::parse(req->getBody());
            std::string name = baseName(j.value("name", ""));
            if (name.empty()) { jsonReply(fail("name required"), std::move(cb)); return; }
            std::filesystem::create_directories("data/help");
            std::ofstream f(std::filesystem::path("data/help") / (name + ".md"), std::ios::binary);
            f << j.value("content", ""); f.close();
            CommandRouter::loadHelpFiles();   // 热生效
            jsonReply(ok(J{{"name", name}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});
    app.registerHandler("/api/help/file/{1}", [](Req, CB&& cb, std::string name) {
        name = baseName(name);
        std::error_code ec;
        std::filesystem::remove(std::filesystem::path("data/help") / (name + ".md"), ec);
        CommandRouter::loadHelpFiles();
        jsonReply(ok(J{{"name", name}}), std::move(cb));
    }, {drogon::Delete});

    // 查看规则包文件原文（data/rules/ 优先，再 rules/）。
    app.registerHandler("/api/rules/file", [](Req req, CB&& cb) {
        std::string file = baseName(req->getParameter("file"));
        if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
        namespace fs = std::filesystem;
        for (const char* d : {"data/rules", "rules", "i18n/rules"}) {
            fs::path p = fs::path(d) / file; std::error_code ec;
            if (fs::exists(p, ec)) {
                std::ifstream f(p, std::ios::binary);
                std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                jsonReply(ok(J{{"file", file}, {"content", body}}), std::move(cb)); return;
            }
        }
        jsonReply(fail("not found"), std::move(cb));
    }, {drogon::Get});

    // 导入规则包：校验 JSON → 写 data/rules/ → 热重载。POST {filename, content}
    app.registerHandler("/api/rules/upload", [](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string fname = baseName(j.value("filename", std::string()));
            std::string content = j.value("content", std::string());
            if (fname.empty() || content.empty()) { jsonReply(fail("filename/content required"), std::move(cb)); return; }
            if (fname.size() < 5 || fname.substr(fname.size() - 5) != ".json") fname += ".json";
            try { auto pj = J::parse(content); if (!pj.is_object()) { jsonReply(fail("规则包应为 JSON 对象"), std::move(cb)); return; } }
            catch (...) { jsonReply(fail("内容不是合法 JSON"), std::move(cb)); return; }
            namespace fs = std::filesystem; std::error_code ec;
            fs::create_directories("data/rules", ec);
            { std::ofstream f(fs::path("data/rules") / fname, std::ios::binary | std::ios::trunc); f << content; }
            int n = CommandRouter::reloadRulePacks({"rules", "data/rules"});
            jsonReply(ok(J{{"loaded", n}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 删除导入的规则包（仅 data/rules/，内置不可删）→ 热重载。POST {file}
    app.registerHandler("/api/rules/delete", [](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string file = baseName(j.value("file", std::string()));
            if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
            if (CommandRouter::isBuiltinRulePack(file)) { jsonReply(fail("内置规则包不可删除"), std::move(cb)); return; }
            namespace fs = std::filesystem; std::error_code ec;
            fs::path p = fs::path("data/rules") / file;
            if (!fs::exists(p, ec)) { p = fs::path("rules") / file; }   // 兼容旧根目录位置
            if (!fs::exists(p, ec)) { jsonReply(fail("未找到该规则包"), std::move(cb)); return; }
            fs::remove(p, ec);
            int n = CommandRouter::reloadRulePacks({"rules", "data/rules"});
            jsonReply(ok(J{{"loaded", n}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 启用/停用规则包：重命名 <base>.json ↔ <base>.json.disabled → 热重载。POST {file, enabled}
    app.registerHandler("/api/rules/toggle", [](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string file = baseName(j.value("file", std::string()));
            bool enable = j.value("enabled", true);
            if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
            std::string base = CommandRouter::ruleBaseFile(file);   // 去 .disabled
            namespace fs = std::filesystem; std::error_code ec;
            // Never rename installed resources: store a user copy so disabling
            // the native profile survives an application update.
            if (!fs::exists(fs::path("data/rules")/base) && !fs::exists(fs::path("data/rules")/(base+".disabled")) &&
                !fs::exists(fs::path("rules")/base) && !fs::exists(fs::path("rules")/(base+".disabled")) &&
                fs::is_regular_file(fs::path("i18n/rules")/base)) {
                fs::create_directories("data/rules");
                fs::copy_file(fs::path("i18n/rules")/base,fs::path("data/rules")/base);
            }
            for (const char* d : {"data/rules", "rules"}) {
                fs::path on = fs::path(d) / base, off = fs::path(d) / (base + ".disabled");
                fs::path from = enable ? off : on, to = enable ? on : off;
                if (fs::exists(from, ec)) { fs::rename(from, to, ec); break; }
                if (fs::exists(to, ec)) break;   // 已是目标状态
            }
            int n = CommandRouter::reloadRulePacks({"rules", "data/rules"});
            jsonReply(ok(J{{"loaded", n}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 在线编辑：校验 JSON → 写回该规则包文件 → 热重载。PUT {file, content}
    app.registerHandler("/api/rules/save", [](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string file = baseName(j.value("file", std::string()));
            std::string content = j.value("content", std::string());
            if (file.empty()) { jsonReply(fail("file required"), std::move(cb)); return; }
            try { auto pj = J::parse(content); if (!pj.is_object()) { jsonReply(fail("规则包应为 JSON 对象"), std::move(cb)); return; } }
            catch (...) { jsonReply(fail("内容不是合法 JSON"), std::move(cb)); return; }
            namespace fs = std::filesystem; std::error_code ec;
            fs::path p = fs::path("data/rules") / file;
            if (!fs::exists(p, ec)) { fs::path r = fs::path("rules") / file; if (fs::exists(r, ec)) p = r; }
            fs::create_directories(p.parent_path(), ec);
            { std::ofstream f(p, std::ios::binary | std::ios::trunc); f << content; }
            int n = CommandRouter::reloadRulePacks({"rules", "data/rules"});
            jsonReply(ok(J{{"loaded", n}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put});

    // ── 黑白名单管理（用户/群 × 黑/白）────────────────────────────
    app.registerHandler("/api/banlist", [st, &cfg, &adapterMgr](Req req, CB&& cb) {
        namespace orm = sqlite_orm;
        try {
            if (req->method() == drogon::Get) {
                J arr = J::array();
                if (st) for (auto& r : st->get_all<BanlistRow>())
                    arr.push_back(J{{"id", r.id}, {"targetType", r.targetType}, {"listType", r.listType},
                                    {"targetId", r.targetId}, {"reason", r.reason}, {"createdAt", r.createdAt}});
                jsonReply(ok(J{{"entries", arr}}), std::move(cb));
            } else {   // POST 新增（去重）
                auto j = J::parse(req->body());
                int type = j.value("targetType", 0), list = j.value("listType", 0);
                std::string id = j.value("targetId", std::string()), reason = j.value("reason", std::string());
                if (id.empty()) { jsonReply(fail("targetId required"), std::move(cb)); return; }
                // listType: 0=黑名单 1=白名单 2=骰娘名单
                if (type < 0 || type > 1 || list < 0 || list > 2) { jsonReply(fail("invalid type/list"), std::move(cb)); return; }
                if (!st) { jsonReply(fail("db not open"), std::move(cb)); return; }
                bool exists = st->count<BanlistRow>(orm::where(
                    orm::c(&BanlistRow::targetType) == type and orm::c(&BanlistRow::listType) == list and
                    orm::c(&BanlistRow::targetId) == id)) > 0;
                if (!exists) {
                    BanlistRow r; r.targetType = type; r.listType = list; r.targetId = id;
                    r.reason = reason; r.createdAt = utils::nowIso8601(); st->insert(r);
                    dice::notice::webManagementNotice(req, cfg, adapterMgr, [&](const auto& name) {
                        return dice::notice::listChanged(type, list, id, name, true, reason);
                    }, "", "", type == 1 ? "group" : "user", id);
                    // WebUI 主动拉黑 → 云黑上报（分享开启时）。
                    if (list == 0) {
                        // WebUI 主动拉黑 → 云黑上报（分享开启时；"[云黑#..]" 前缀条目内部自动跳过防回声）。
                        dice::cloudban::CloudbanService::instance().reportToCloud(
                            type == 0 ? "user" : "group", id, "other", reason);
                    }
                }
                jsonReply(ok(J{{"saved", true}}), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});

    app.registerHandler("/api/banlist/{1}", [st, &cfg, &adapterMgr](Req req, CB&& cb, int rowId) {
        namespace orm = sqlite_orm;
        try { if (st) {
                  auto row = st->get_pointer<BanlistRow>(rowId);
                  st->remove_all<BanlistRow>(orm::where(orm::c(&BanlistRow::id) == rowId));
                  if (row) dice::notice::webManagementNotice(req, cfg, adapterMgr, [&](const auto& name) {
                      return dice::notice::listChanged(row->targetType, row->listType, row->targetId, name, false);
                  }, "", "", row->targetType == 1 ? "group" : "user", row->targetId);
              }
              jsonReply(ok(J{{"removed", true}}), std::move(cb)); }
        catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Delete});

    // 仅白名单模式开关（dice.whitelist_only）。
    app.registerHandler("/api/banlist/whitelist-only", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                cfg.set<bool>("dice/whitelist_only", j.value("enabled", false));
                cfg.save();
            }
            bool on = cfg.getAll().value("dice", J::object()).value("whitelist_only", false);
            jsonReply(ok(J{{"enabled", on}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ── 定时任务 CRUD (#48) ────────────────────────────────────
    auto schedToJson = [](const ScheduledTaskRow& r) {
        return J{{"id", r.id}, {"name", r.name}, {"adapterId", r.adapterId}, {"platform", r.platform},
                 {"targetType", r.targetType}, {"targetId", r.targetId}, {"cronTime", r.cronTime},
                 {"days", r.days}, {"content", r.content}, {"enabled", r.enabled != 0},
                 {"lastRun", r.lastRun},
                 {"action", r.action.empty() ? "send" : r.action}, {"condition", r.condition},
                 {"triggerType", r.triggerType.empty() ? "daily" : r.triggerType},
                 {"intervalMin", r.intervalMin}, {"onceDate", r.onceDate}};
    };
    // 保存前校验（拼错的条件/畸形时刻以前会静默存库，跑起来才出怪行为）。
    // 返回空串=通过，否则为错误消息。校验规则与 CommandRouter::evalScheduledCondition 对齐。
    static auto schedValidate = [](const ScheduledTaskRow& r) -> std::string {
        auto validHM = [](const std::string& s) {
            if (s.size() != 5 || s[2] != ':') return false;
            for (int i : {0, 1, 3, 4}) if (s[i] < '0' || s[i] > '9') return false;
            int h = (s[0]-'0')*10 + (s[1]-'0'), m = (s[3]-'0')*10 + (s[4]-'0');
            return h < 24 && m < 60;
        };
        auto validYMD = [](const std::string& s) {
            if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
            for (int i : {0,1,2,3,5,6,8,9}) if (s[i] < '0' || s[i] > '9') return false;
            int mo = (s[5]-'0')*10 + (s[6]-'0'), dd = (s[8]-'0')*10 + (s[9]-'0');
            return mo >= 1 && mo <= 12 && dd >= 1 && dd <= 31;
        };
        const std::string ttype = r.triggerType.empty() ? "daily" : r.triggerType;
        if (ttype != "daily" && ttype != "interval" && ttype != "once")
            return "triggerType must be daily|interval|once";
        const bool silence = r.action == "silence" || r.action == "unsilence";
        if (r.targetId.empty()) return "targetId required";
        if (ttype == "interval") {
            if (r.intervalMin < 1 || r.intervalMin > 10080) return "intervalMin must be 1-10080";
        } else {
            if (!validHM(r.cronTime)) return "cronTime must be HH:MM";
        }
        if (ttype == "once" && !validYMD(r.onceDate)) return "onceDate must be YYYY-MM-DD";
        if (r.targetType != "group" && r.targetType != "private") return "targetType must be group|private";
        if (r.targetId == "*" && r.targetType != "group") return "targetId=* (all groups) requires targetType=group";
        if (!r.action.empty() && r.action != "send" && r.action != "leave" && r.action != "lua" && r.action != "command" && !silence)
            return "action must be send|leave|lua|command|silence|unsilence";
        if (r.action == "leave" && r.targetType != "group") return "action=leave requires a group target";
        if (r.action != "leave" && !silence && r.content.empty()) return "content required";
        if (!CommandRouter::isValidScheduledCondition(r.condition))
            return "condition must be empty or inactive>=N (ops: >= > <= < ==)";
        std::stringstream ss(r.days); std::string d;
        while (std::getline(ss, d, ',')) {
            if (d.empty()) continue;
            if (d.size() != 1 || d[0] < '0' || d[0] > '6') return "days must be comma-separated 0-6";
        }
        return {};
    };
    // 开关全局静默作用于账号，不针对某个会话，也没有内容与条件。
    static auto schedNormalize = [](ScheduledTaskRow& r) {
        if (r.action != "silence" && r.action != "unsilence") return;
        r.targetType = "private"; r.targetId = "global"; r.content.clear(); r.condition.clear();
    };
    // 当前配置时区 "HH:MM" / "YYYY-MM-DD"（lastRun 播种用）。
    static auto schedNow = [](std::string& hm, std::string& ymd) {
        const std::time_t now = std::time(nullptr);
        hm = utils::formatTimeInTimezone(now, "%H:%M");
        ymd = utils::formatTimeInTimezone(now, "%Y-%m-%d");
    };
    app.registerHandler("/api/schedules", [st, schedToJson, &cfg, &adapterMgr](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Get) {
                J arr = J::array();
                for (auto& r : st->get_all<ScheduledTaskRow>()) arr.push_back(schedToJson(r));
                jsonReply(ok(arr), std::move(cb));
            } else {
                auto j = J::parse(req->body());
                ScheduledTaskRow r;
                r.name = j.value("name", std::string("任务"));
                r.adapterId = j.value("adapterId", std::string());
                r.platform = j.value("platform", std::string("onebot_v11"));
                r.targetType = j.value("targetType", std::string("group"));
                r.targetId = j.value("targetId", std::string());
                r.cronTime = j.value("cronTime", std::string("09:00"));
                r.days = j.value("days", std::string());
                r.content = j.value("content", std::string());
                r.enabled = j.value("enabled", true) ? 1 : 0;
                r.action = j.value("action", std::string("send"));
                r.condition = j.value("condition", std::string());
                r.triggerType = j.value("triggerType", std::string("daily"));
                if (r.triggerType == "daily") r.triggerType = "";   // 默认类型存空，兼容旧行
                r.intervalMin = j.value("intervalMin", 0);
                r.onceDate = j.value("onceDate", std::string());
                r.lastRun = ""; r.createdAt = "";
                schedNormalize(r);
                if (auto err = schedValidate(r); !err.empty()) { jsonReply(fail(err), std::move(cb)); return; }
                // lastRun 播种：daily 时刻已过 → 从明天开始（补发窗口会把「刚建的
                // 09:00 任务」在 09:30 立刻触发，吓人）；interval → 从现在起算一个
                // 间隔后首发；once → 留空等 onceDate 到点。
                std::string hm, ymd; schedNow(hm, ymd);
                if (r.enabled && r.triggerType.empty() && r.cronTime <= hm) r.lastRun = ymd;
                if (r.triggerType == "interval") r.lastRun = ymd + " " + hm;
                int id = st->insert(r);
                dice::notice::webManagementNotice(req, cfg, adapterMgr, [&](const auto&) {
                    return dice::notice::scheduleChanged(r, "新增");
                }, r.platform, r.adapterId, r.targetType == "private" ? "user" : "group", r.targetId);
                jsonReply(ok(J{{"id", id}}), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});
    app.registerHandler("/api/schedules/{1}", [st, &cfg, &adapterMgr](Req req, CB&& cb, const std::string& sid) {
        try {
            int id = 0;
            try { id = std::stoi(sid); } catch (...) { jsonReply(fail("bad id"), std::move(cb)); return; }
            if (req->method() == drogon::Delete) {
                auto row = st->get_pointer<ScheduledTaskRow>(id);
                st->remove<ScheduledTaskRow>(id);
                if (row) dice::notice::webManagementNotice(req, cfg, adapterMgr, [&](const auto&) {
                    return dice::notice::scheduleChanged(*row, "删除");
                }, row->platform, row->adapterId, row->targetType == "private" ? "user" : "group", row->targetId);
                jsonReply(ok(), std::move(cb));
            } else {
                auto j = J::parse(req->body());
                auto rp = st->get_pointer<ScheduledTaskRow>(id);
                if (!rp) { jsonReply(fail("task not found"), std::move(cb)); return; }
                auto r = *rp;
                const std::string oldCron = r.cronTime; const int oldEnabled = r.enabled;
                const std::string oldType = r.triggerType; const int oldInterval = r.intervalMin;
                const std::string oldOnce = r.onceDate;
                if (j.contains("name")) r.name = j["name"].get<std::string>();
                if (j.contains("adapterId")) r.adapterId = j["adapterId"].get<std::string>();
                if (j.contains("platform")) r.platform = j["platform"].get<std::string>();
                if (j.contains("targetType")) r.targetType = j["targetType"].get<std::string>();
                if (j.contains("targetId")) r.targetId = j["targetId"].get<std::string>();
                if (j.contains("cronTime")) r.cronTime = j["cronTime"].get<std::string>();
                if (j.contains("days")) r.days = j["days"].get<std::string>();
                if (j.contains("content")) r.content = j["content"].get<std::string>();
                if (j.contains("enabled")) r.enabled = j["enabled"].get<bool>() ? 1 : 0;
                if (j.contains("action")) r.action = j["action"].get<std::string>();
                if (j.contains("condition")) r.condition = j["condition"].get<std::string>();
                if (j.contains("triggerType")) {
                    r.triggerType = j["triggerType"].get<std::string>();
                    if (r.triggerType == "daily") r.triggerType = "";
                }
                if (j.contains("intervalMin")) r.intervalMin = j["intervalMin"].get<int>();
                if (j.contains("onceDate")) r.onceDate = j["onceDate"].get<std::string>();
                schedNormalize(r);
                if (auto err = schedValidate(r); !err.empty()) { jsonReply(fail(err), std::move(cb)); return; }
                // 触发定义变了（类型/时刻/间隔/日期）或重新启用 → 重新播种 lastRun：
                //   daily    时刻已过今天 → 明天开始；没过 → 今天照常触发
                //   interval 从现在起算一个间隔
                //   once     清空重新武装（改到过去的日期会在下个 tick 标记完成）
                const bool trigChanged = r.cronTime != oldCron || r.triggerType != oldType
                    || r.intervalMin != oldInterval || r.onceDate != oldOnce;
                if (trigChanged || (r.enabled && !oldEnabled)) {
                    std::string hm, ymd; schedNow(hm, ymd);
                    if (r.triggerType == "interval")   r.lastRun = ymd + " " + hm;
                    else if (r.triggerType == "once")  r.lastRun = "";
                    else                               r.lastRun = (r.cronTime <= hm) ? ymd : std::string();
                }
                st->update(r);
                dice::notice::webManagementNotice(req, cfg, adapterMgr, [&](const auto&) {
                    return dice::notice::scheduleChanged(r, "修改");
                }, r.platform, r.adapterId, r.targetType == "private" ? "user" : "group", r.targetId);
                jsonReply(ok(), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put, drogon::Delete});

    // ── Dice Roll ─────────────────────────────────────────────
    app.registerHandler("/api/dice/roll", [&engine](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            auto expr = j.value("expression", "1d100");
            auto result = engine.roll(expr);
            if (result.ok()) {
                jsonReply(ok(J{{"expression", result.expression},{"result", result.formattedOutput},{"detail", result.detail}}), std::move(cb));
            } else {
                jsonReply(fail(result.error, result.errorCode), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // ── Replies ───────────────────────────────────────────────
    app.registerHandler("/api/replies", [st, &replyMgr](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Get) {
                auto rows = st->get_all<ReplyRuleRow>(orm::order_by(&ReplyRuleRow::priority));
                J arr = J::array();
                const auto scope = req->getParameter("scope");
                const auto target = req->getParameter("target");
                // Unfiltered calls retain the old all-rules API contract. The
                // WebUI requests an editable collection, not inherited rows.
                if (!scope.empty()) {
                    if (auto err = reply_channel_scope::validate(scope, target); !err.empty()) {
                        jsonReply(fail(err), std::move(cb)); return;
                    }
                }
                for (auto& r : rows) {
                    if (!scope.empty() && (r.channelScope != scope || r.channelTarget != target)) continue;
                    arr.push_back(replyToJson(r));
                }
                auto result = ok(arr);
                if (!scope.empty()) result["replyScope"] = {{"scope", scope}, {"target", target}};
                jsonReply(result, std::move(cb));
            } else if (req->method() == drogon::Post) {
                auto j = J::parse(req->body());
                ReplyRule rule = replyRuleFromJson(j);
                rule.legacyReferences = false; // new rules never silently opt into legacy name lookup
                if (auto err = replyRuleValidate(rule); !err.empty()) { jsonReply(fail(err), std::move(cb)); return; }
                bool deduplicated = false;
                int id = replyMgr.addRule(rule, &deduplicated);
                if (id < 0) { jsonReply(fail("add failed"), std::move(cb)); return; }
                auto row = st->get<ReplyRuleRow>(id);
                auto result = replyToJson(row);
                result["deduplicated"] = deduplicated;
                jsonReply(ok(result), std::move(cb));
            } else { jsonReply(fail("Method not allowed"), std::move(cb)); }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});

    // PUT/DELETE /api/replies/{id}
    app.registerHandler("/api/replies/{1}", [st, &replyMgr](Req req, CB&& cb, const std::string& id) {
        try {
            int rid = std::stoi(id);
            if (req->method() == drogon::Put || req->method() == drogon::Patch) {
                auto j = J::parse(req->body());
                auto existing = st->get<ReplyRuleRow>(rid);   // for fields not in the body
                // 以现值（含 conditions/results/触发限制）打底，body 覆盖其上再重建。
                // 以前只回填 matchContent 等五个旧标量：网页开关一下（PUT {enabled}）
                // 就把多条件/多回复规则静默塌成单条件，触发限制也被重置。
                J base = replyToJson(existing);
                const bool legacyReferences = base.value("legacyReferences", false);
                for (auto& [k, v] : j.items()) base[k] = v;
                base["legacyReferences"] = legacyReferences;
                if (j.contains("results") && !j.contains("resultWeights")) base.erase("resultWeights");
                ReplyRule rule = replyRuleFromJson(base);
                if (auto err = replyRuleValidate(rule); !err.empty()) { jsonReply(fail(err), std::move(cb)); return; }
                bool deduplicated = false;
                if (!replyMgr.updateRule(rid, rule, &deduplicated)) { jsonReply(fail("not found"), std::move(cb)); return; }
                auto row = st->get<ReplyRuleRow>(rid);
                auto result = replyToJson(row);
                result["deduplicated"] = deduplicated;
                jsonReply(ok(result), std::move(cb));
            } else if (req->method() == drogon::Delete) {
                st->remove<ReplyRuleRow>(rid);
                replyMgr.loadRules();
                jsonReply(ok(nullptr), std::move(cb));
            } else { jsonReply(fail("Method not allowed"), std::move(cb)); }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put, drogon::Delete, drogon::Patch});

    // ── Decks ─────────────────────────────────────────────────
    app.registerHandler("/api/decks", [st, &cardDeck](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Get) {
                auto rows = st->get_all<DeckRow>();
                J arr = J::array();
                for (auto& r : rows) arr.push_back(J{{"id",r.id},{"name",r.name},{"cards",J::parse(r.cards.empty()?"[]":r.cards)}});
                // Also include file-loaded decks from CardDeck, grouped by FILE
                int nextId = (int)rows.size() + 1000;
                std::map<std::pair<bool, std::string>, J> fileGroups; // (bundled, filename) → meta
                for (auto& name : cardDeck.deckNames()) {
                    auto source = cardDeck.getSourceInfo(name);
                    if (!source) {
                        // Built-in deck: show without file
                        J g;
                        g["filename"] = "";
                        g["title"] = name;
                        g["source"] = "builtin";
                        g["readonly"] = true;
                        g["author"] = nullptr;
                        g["version"] = nullptr;
                        g["date"] = nullptr;
                        g["entries"] = J::array({name});
                        g["id"] = nextId++;
                        arr.push_back(g);
                        continue;
                    }
                    const auto key = std::make_pair(source->bundled, source->filename);
                    if (!fileGroups.count(key)) {
                        J g;
                        g["filename"] = source->filename;
                        g["title"] = source->filename;
                        g["source"] = source->bundled ? "builtin" : "user";
                        g["readonly"] = source->bundled;
                        g["author"] = nullptr;
                        g["version"] = nullptr;
                        g["date"] = nullptr;
                        g["entries"] = J::array();
                        fileGroups[key] = g;
                    }
                    fileGroups[key]["entries"].push_back(name);
                }
                for (auto& pair : fileGroups) {
                    auto& g = pair.second;
                    const auto info = cardDeck.fileInfo({pair.first.second, pair.first.first});
                    for (const auto& [field, value] : {std::pair{"title", info.title}, {"author", info.author},
                            {"version", info.version}, {"date", info.date}, {"description", info.brief}})
                        if (!value.empty()) g[field] = value;
                    // Separate entries: regular vs hidden (underscore prefix)
                    J regular = J::array(), hidden = J::array();
                    for (auto& e : g["entries"]) {
                        std::string en = e.get<std::string>();
                        if (!en.empty() && en[0] == '_') hidden.push_back(en);
                        else regular.push_back(en);
                    }
                    g["entries"] = regular;
                    g["hidden_entries"] = hidden;
                    g["id"] = nextId++;
                    arr.push_back(g);
                }
                jsonReply(ok(arr), std::move(cb));
            } else if (req->method() == drogon::Post) {
                auto j = J::parse(req->body());
                DeckRow d;
                d.name = j.value("name", "");
                d.cards = j.value("cards", J::array()).dump();
                d.createdAt = utils::nowIso8601();
                d.id = st->insert(d);
                jsonReply(ok(J{{"id",d.id},{"name",d.name}}), std::move(cb));
            } else { jsonReply(fail("Method not allowed"), std::move(cb)); }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});

    app.registerHandler("/api/decks/{1}", [st](Req req, CB&& cb, const std::string& id) {
        try {
            int did = std::stoi(id);
            if (req->method() == drogon::Delete) {
                st->remove<DeckRow>(did);
                jsonReply(ok(), std::move(cb));
            } else if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                auto d = st->get<DeckRow>(did);
                if (j.contains("name")) d.name = j["name"];
                if (j.contains("cards")) d.cards = j["cards"].dump();
                st->update(d);
                jsonReply(ok(), std::move(cb));
            } else { jsonReply(fail("Method not allowed"), std::move(cb)); }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put, drogon::Delete});

    // ── Sessions ──────────────────────────────────────────────
    auto logUsageCache = std::make_shared<log_usage::Cache>();
    auto logBriefCache = std::make_shared<log_usage::BriefCache>();
    // 群号 → 群名：群设置里记录的群名优先，其次已连接账号的群缓存。
    auto groupNamesFor = [&db, &adapterMgr](const std::set<std::string>& ids) {
        std::map<std::string, std::string> names;
        if (ids.empty()) return names;
        if (auto* st = db.getStorage()) {
            try {
                // 当前页只查对应群名；分批限制绑定变量数量，不再枚举全部群设置。
                std::vector<std::string> batch;
                auto readBatch = [&] {
                    for (const auto& row : st->get_all<GroupSettingRow>(orm::where(
                             orm::c(&GroupSettingRow::key) == std::string("name") && orm::in(&GroupSettingRow::groupId, batch))))
                        if (!row.value.empty() && row.value != row.groupId) names.emplace(row.groupId, row.value);
                    batch.clear();
                };
                for (const auto& id : ids) { batch.push_back(id); if (batch.size() == 500) readBatch(); }
                if (!batch.empty()) readBatch();
            } catch (...) {}
        }
        for (const auto& id : ids) {
            if (names.count(id)) continue;
            for (const auto& adapter : adapterMgr.allAdapters()) {
                const auto name = adapter->getGroupName(id);
                if (!name.empty() && name != id) { names.emplace(id, name); break; }
            }
        }
        return names;
    };
    // 本地缓存的日志图片（文件名 log<日志号>_*）计入占用；wanted 为空表示统计全部日志。
    auto addImageBytes = [](log_usage::UsageMap& usage, const std::set<int>* wanted) {
        namespace fs = std::filesystem;
        std::error_code imageEc;
        for (const auto& dir : {image_resources::cacheDirectory("log"), std::filesystem::path("data/logs/images"), std::filesystem::path("../data/logs/images")}) {
            imageEc.clear();
            if (!fs::is_directory(dir, imageEc)) continue;
            for (const auto& entry : fs::directory_iterator(dir, imageEc)) {
                if (!entry.is_regular_file(imageEc)) continue;
                const std::string filename = dnx_u8str(entry.path().filename());
                if (filename.rfind("log", 0) != 0) continue;
                const auto underscore = filename.find('_', 3);
                if (underscore == std::string::npos || underscore == 3) continue;
                int logId = 0;
                try { logId = std::stoi(filename.substr(3, underscore - 3)); }
                catch (...) { continue; }
                if (wanted && !wanted->count(logId)) continue;
                const auto bytes = entry.file_size(imageEc);
                if (!imageEc) usage[logId].imageBytes += static_cast<std::uint64_t>(bytes);
                imageEc.clear();
            }
            break;
        }
    };
    // 日志行自身字段的字节数（与消息字节一起构成数据库内容占用）。
    auto logRowBytes = [](const GameLogRow& r) -> std::uint64_t {
        return sizeof(r.id) + sizeof(r.status) + r.groupId.size() + r.gmId.size() + r.name.size()
            + r.players.size() + r.customRules.size() + r.createdAt.size();
    };
    auto logGameMeta = [](const GameLogRow& r) {
        std::pair<std::string, std::string> meta;
        try {
            auto parsed = J::parse(r.customRules, nullptr, false);
            if (parsed.is_object()) meta = {parsed.value("gameCode", ""), parsed.value("gameName", "")};
        } catch (...) {}
        return meta;
    };
    app.registerHandler("/api/logs", [lst, &db, logUsageCache, logBriefCache, groupNamesFor, addImageBytes,
                                      logRowBytes, logGameMeta](Req req, CB&& cb) {
        try {
            std::string gid = req->getParameter("groupId");
            auto rows = lst->get_all<GameLogRow>();
            auto* raw = db.getLogConnection();

            // SQLite 无法精确拆分出单行占用页数；这里按该日志实际保存的字段字节数
            // 统计数据库内容，并与本地缓存图片的真实文件大小相加。这样既不会把
            // 整个 logs.db 的空闲页重复分摊，也能准确反映图片带来的主要磁盘占用。
            // 消息统计在数据库内聚合，大型日志库不会被整份读入内存。
            auto itemFor = [&](const GameLogRow& r, const log_usage::Usage& size, const std::string& groupName) {
                const auto [gameCode, gameName] = logGameMeta(r);
                return J{
                    {"id", r.id}, {"groupId", r.groupId}, {"groupName", groupName}, {"gmId", r.gmId},
                    {"name", r.name.empty() ? ("log" + std::to_string(r.id)) : r.name},
                    {"status", r.status}, {"createdAt", r.createdAt},
                    {"lastAt", size.lastAt}, {"count", size.count},
                    {"storageBytes", size.databaseBytes + logRowBytes(r) + size.imageBytes},
                    {"imageBytes", size.imageBytes},
                    {"gameCode", gameCode}, {"gameName", gameName}
                };
            };

            if (req->getParameter("page").empty()) {
                // 不带分页参数：一次返回全部日志（旧接口）。
                log_usage::UsageMap usage;
                if (raw) logUsageCache->snapshot(raw, usage);
                addImageBytes(usage, nullptr);
                std::set<std::string> groupIds;
                for (const auto& r : rows) groupIds.insert(r.groupId);
                const auto names = groupNamesFor(groupIds);
                J arr = J::array();
                for (const auto& r : rows) {
                    if (!gid.empty() && r.groupId != gid) continue;
                    const auto name = names.find(r.groupId);
                    arr.push_back(itemFor(r, usage[r.id], name == names.end() ? std::string() : name->second));
                }
                jsonReply(ok(arr), std::move(cb));
                return;
            }

            // 分页：筛选与排序在服务端完成，只为当前页统计消息字节数。
            auto intParam = [&](const char* key, int fallback) {
                try { return std::stoi(req->getParameter(key)); } catch (...) { return fallback; }
            };
            const int page = (std::max)(1, intParam("page", 1));
            const int size = std::clamp(intParam("size", 20), 1, 100);
            auto lowerAscii = [](std::string text) {
                for (auto& c : text) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                return text;
            };
            const std::string query = lowerAscii(utils::trim(req->getParameter("q")));
            std::string sortKey = req->getParameter("sort");
            if (sortKey.empty()) sortKey = "lastAt";
            const bool descending = req->getParameter("dir") != "asc";

            std::set<std::string> groupIds;
            for (const auto& r : rows) groupIds.insert(r.groupId);
            const auto names = groupNamesFor(groupIds);
            struct Entry { const GameLogRow* row; std::string groupName, gameCode, gameName; };
            std::vector<Entry> list;
            list.reserve(rows.size());
            for (const auto& r : rows) {
                if (!gid.empty() && r.groupId != gid) continue;
                const auto name = names.find(r.groupId);
                auto [gameCode, gameName] = logGameMeta(r);
                Entry entry{&r, name == names.end() ? std::string() : name->second, std::move(gameCode), std::move(gameName)};
                if (!query.empty()) {
                    const std::string label = r.name.empty() ? ("log" + std::to_string(r.id)) : r.name;
                    bool hit = false;
                    for (const std::string* field : std::initializer_list<const std::string*>{
                             &label, &r.groupId, &entry.groupName, &entry.gameCode, &entry.gameName, &r.gmId})
                        if (lowerAscii(*field).find(query) != std::string::npos) { hit = true; break; }
                    if (!hit) continue;
                }
                list.push_back(std::move(entry));
            }

            // 条数与最后更新只需索引；按占用排序才需要完整汇总（有缓存）。
            log_usage::BriefMap brief;
            log_usage::UsageMap full;
            if (raw && (sortKey == "count" || sortKey == "lastAt")) logBriefCache->snapshot(raw, brief);
            if (raw && sortKey == "storage") { logUsageCache->snapshot(raw, full); addImageBytes(full, nullptr); }
            auto briefOf = [&](int id) { const auto it = brief.find(id); return it == brief.end() ? log_usage::Brief{} : it->second; };
            auto storageOf = [&](const GameLogRow& r) {
                const auto it = full.find(r.id);
                return logRowBytes(r) + (it == full.end() ? 0 : it->second.databaseBytes + it->second.imageBytes);
            };
            auto textCompare = [](const std::string& a, const std::string& b) { return a.compare(b); };
            auto compare = [&](const Entry& a, const Entry& b) -> int {
                const auto& x = *a.row; const auto& y = *b.row;
                if (sortKey == "name") return textCompare(x.name, y.name);
                if (sortKey == "group") return textCompare(a.groupName + " (" + x.groupId + ")", b.groupName + " (" + y.groupId + ")");
                if (sortKey == "status") return x.status - y.status;
                if (sortKey == "count") return briefOf(x.id).count - briefOf(y.id).count;
                if (sortKey == "storage") { const auto l = storageOf(x), r = storageOf(y); return l < r ? -1 : l > r ? 1 : 0; }
                if (sortKey == "game") return textCompare(a.gameName + " " + a.gameCode, b.gameName + " " + b.gameCode);
                if (sortKey == "creator") return textCompare(x.gmId, y.gmId);
                if (sortKey == "createdAt") return textCompare(x.createdAt, y.createdAt);
                const auto l = briefOf(x.id).lastId, r = briefOf(y.id).lastId;   // lastAt：消息编号随时间递增
                return l < r ? -1 : l > r ? 1 : textCompare(x.createdAt, y.createdAt);
            };
            std::stable_sort(list.begin(), list.end(), [&](const Entry& a, const Entry& b) {
                int result = compare(a, b);
                if (result == 0) result = a.row->id - b.row->id;
                return descending ? result > 0 : result < 0;
            });

            const std::size_t total = list.size();
            const std::size_t first = (std::min)(total, static_cast<std::size_t>(page - 1) * static_cast<std::size_t>(size));
            const std::size_t last = (std::min)(total, first + static_cast<std::size_t>(size));
            std::vector<int> pageIds;
            std::set<int> pageIdSet;
            for (std::size_t i = first; i < last; ++i) { pageIds.push_back(list[i].row->id); pageIdSet.insert(list[i].row->id); }
            log_usage::UsageMap pageUsage;
            if (raw) log_usage::aggregateFor(raw, pageIds, pageUsage);
            addImageBytes(pageUsage, &pageIdSet);
            J items = J::array();
            for (std::size_t i = first; i < last; ++i)
                items.push_back(itemFor(*list[i].row, pageUsage[list[i].row->id], list[i].groupName));
            jsonReply(ok(J{{"items", items}, {"total", total}, {"page", page}, {"size", size}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});
    // 跨群团务会话：进行中的会话从索引读取，已结团的会话从日志元数据恢复。
    app.registerHandler("/api/game-sessions", [&luaMod, &db, groupNamesFor](Req req, CB&& cb) {
        try {
            game_sessions::Options options;
            options.paginated = !req->getParameter("page").empty();
            options.page = game_sessions::integerParameter(req->getParameter("page"), 1);
            options.size = game_sessions::integerParameter(req->getParameter("size"), 20);
            options.query = utils::trim(req->getParameter("q"));
            if (!req->getParameter("sort").empty()) options.sort = req->getParameter("sort");
            options.direction = req->getParameter("dir");
            const auto snapshot = luaMod.confIndexedSnapshot("game:index", "sessions", "game:session:",
                {"__name", "__areas", "__gms", "__pls"});
            jsonReply(ok(game_sessions::list(db.getLogConnection(), snapshot, options, groupNamesFor)), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // WebUI ??????????? .game over ?????????????????
    // ??????????????????????????????????????
    // ??????????????????????????????????????
    app.registerHandler("/api/game-sessions/{1}", [&luaMod, lst, st](Req req, CB&& cb, const std::string& code) {
        try {
            if (code.empty() || code.size() > 64) { jsonReply(fail("invalid game code"), std::move(cb)); return; }

            auto index = J::parse(luaMod.confGet("game:index", "sessions"), nullptr, false);
            if (!index.is_object()) index = J::object();
            std::string sessionId;
            if (index.contains(code) && index[code].is_string()) sessionId = index[code].get<std::string>();

            std::vector<GameLogRow> gameLogs;
            for (auto& log : lst->get_all<GameLogRow>()) {
                auto meta = J::parse(log.customRules, nullptr, false);
                if (meta.is_object() && meta.value("gameCode", "") == code) gameLogs.push_back(std::move(log));
            }
            if (sessionId.empty() && gameLogs.empty()) {
                jsonReply(fail("game session not found"), std::move(cb));
                return;
            }

            auto detachLiveSession = [&]() {
                if (sessionId.empty()) return;
                const std::string scope = "game:session:" + sessionId;
                auto areas = J::parse(luaMod.confGet(scope, "__areas"), nullptr, false);
                std::vector<std::tuple<std::string, std::string, std::string>> changes;
                if (areas.is_array()) for (const auto& area : areas) if (area.is_string()) {
                    const std::string groupScope = "game:" + area.get<std::string>();
                    // ???????????????????????
                    if (luaMod.confGet(groupScope, "__session") == sessionId)
                        changes.emplace_back(groupScope, "__session", "");
                }
                for (const auto& [key, value] : luaMod.confAllOf(scope)) {
                    (void)value;
                    changes.emplace_back(scope, key, "");
                }
                index.erase(code);
                changes.emplace_back("game:index", "sessions", index.dump());
                if (!luaMod.confSetBatch(changes)) throw std::runtime_error("failed to update game session state");
            };

            auto endRunningLogs = [&]() {
                std::vector<std::pair<std::string, int>> ended;
                lst->transaction([&] {
                    for (auto& log : gameLogs) if (log.status == 0) {
                        log.status = 2;
                        lst->update(log);
                        ended.emplace_back(log.groupId, log.id);
                    }
                    return true;
                });
                // activeLog ????????/??????????? logId ?????
                // ?????????????????????
                if (st && !ended.empty()) st->transaction([&] {
                    for (const auto& [groupId, logId] : ended) {
                        const std::string id = std::to_string(logId);
                        auto activeRows = st->get_all<GroupSettingRow>(orm::where(
                            orm::c(&GroupSettingRow::groupId) == groupId
                            and orm::c(&GroupSettingRow::key) == std::string("activeLog")
                            and orm::c(&GroupSettingRow::value) == id));
                        for (auto& active : activeRows) {
                            active.value.clear();
                            st->update(active);
                            auto names = st->get_all<GroupSettingRow>(orm::where(
                                orm::c(&GroupSettingRow::platform) == active.platform
                                and orm::c(&GroupSettingRow::groupId) == active.groupId
                                and orm::c(&GroupSettingRow::key) == std::string("activeLogName")));
                            for (auto& name : names) { name.value.clear(); st->update(name); }
                        }
                    }
                    return true;
                });
                return ended.size();
            };

            if (req->method() == drogon::Put) {
                detachLiveSession();
                const auto ended = endRunningLogs();
                jsonReply(ok(J{{"endedLogs", ended}}), std::move(cb));
                return;
            }
            if (req->method() == drogon::Delete) {
                detachLiveSession();
                const auto ended = endRunningLogs();
                int detached = 0;
                lst->transaction([&] {
                    for (auto& log : gameLogs) {
                        auto meta = J::parse(log.customRules, nullptr, false);
                        if (!meta.is_object()) continue;
                        meta.erase("gameCode");
                        meta.erase("gameName");
                        log.customRules = meta.dump();
                        lst->update(log);
                        ++detached;
                    }
                    return true;
                });
                jsonReply(ok(J{{"detachedLogs", detached}, {"endedLogs", ended}}), std::move(cb));
                return;
            }
            jsonReply(fail("Method not allowed"), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put, drogon::Delete});

    // 本机各账号与旧配置里的骰娘账号，预览据此认出骰娘的消息。
    auto logSelfIds = [&adapterMgr, &cfg] {
        std::set<std::string> ids;
        for (const auto& adapter : adapterMgr.allAdapters()) if (adapter) ids.insert(adapter->getLoginId());
        ids.insert(cfg.get<std::string>("dice/self_qq", ""));
        ids.erase("");
        return ids;
    };
    auto afterParameter = [](const Req& req) {
        return (std::max)(0, game_sessions::integerParameter(req->getParameter("after"), 0));
    };

    // GET /api/game-sessions/{code}/items?after=<编号> — 面板预览用：同一团号的各群日志按时间合并。
    app.registerHandler("/api/game-sessions/{1}/items", [lst, groupNamesFor, logGameMeta, logSelfIds, afterParameter](Req req, CB&& cb, const std::string& code) {
        try {
            std::vector<int> ids; std::map<int, std::string> groups; std::set<std::string> groupIds;
            std::string name; bool active = false;
            for (const auto& log : lst->get_all<GameLogRow>()) {
                const auto [gameCode, gameName] = logGameMeta(log);
                if (code.empty() || gameCode != code) continue;
                if (name.empty()) name = gameName;
                active = active || log.status == 0;
                ids.push_back(log.id); groups[log.id] = log.groupId; groupIds.insert(log.groupId);
            }
            if (ids.empty()) { jsonReply(fail("not found"), std::move(cb)); return; }
            const auto names = groupNamesFor(groupIds);
            std::map<int, std::string> scenes;
            for (const auto& [id, groupId] : groups) {
                const auto found = names.find(groupId);
                scenes[id] = found == names.end() ? "群 " + groupId : found->second;
            }
            J data = log_preview::summary(*lst, ids);
            data["name"] = name; data["active"] = active;
            data["items"] = log_preview::items(*lst, ids, afterParameter(req), logSelfIds(), scenes);
            jsonReply(ok(data), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // POST /api/game-sessions/{code}/export {groupNames:{groupId: displayName}, format:txt|csv|html}
    // 将同一团号的各群日志按时间合并；〔场景：…〕是纯正文标记，不使用 <…> 以免被染色器当作发言标题。
    app.registerHandler("/api/game-sessions/{1}/export", [lst](Req req, CB&& cb, const std::string& code) {
        try {
            J groupNames = J::object();
            std::string fmt = "txt";
            try {
                auto payload = J::parse(req->body(), nullptr, false);
                if (payload.is_object()) {
                    if (payload["groupNames"].is_object()) groupNames = payload["groupNames"];
                    fmt = payload.value("format", "txt");
                }
            } catch (...) {}
            struct Line { GameLogMessageRow msg; std::string groupId; int order = 0; };
            std::vector<Line> lines; std::string gameName;
            for (const auto& log : lst->get_all<GameLogRow>()) {
                try {
                    auto meta = J::parse(log.customRules, nullptr, false);
                    if (!meta.is_object() || meta.value("gameCode", "") != code) continue;
                    if (gameName.empty()) gameName = meta.value("gameName", "");
                } catch (...) { continue; }
                auto msgs = lst->get_all<GameLogMessageRow>(orm::where(orm::c(&GameLogMessageRow::logId) == log.id),
                                                            orm::order_by(&GameLogMessageRow::id).asc());
                for (auto& msg : msgs) lines.push_back(Line{std::move(msg), log.groupId, log.id});
            }
            if (lines.empty()) { jsonReply(fail("no logs for game code"), std::move(cb)); return; }
            std::sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) {
                if (a.msg.createdAt != b.msg.createdAt) return a.msg.createdAt < b.msg.createdAt;
                if (a.order != b.order) return a.order < b.order;
                return a.msg.id < b.msg.id;
            });
            auto scene = [&](const std::string& groupId) {
                std::string s = (groupNames.contains(groupId) && groupNames[groupId].is_string()) ? groupNames[groupId].get<std::string>() : ("群 " + groupId);
                for (char& c : s) { if (c == '<') c = '('; else if (c == '>') c = ')'; else if (c == '\r' || c == '\n') c = ' '; }
                return s;
            };
            auto escCsv = [](const std::string& value) {
                std::string out = "\"";
                for (char ch : value) { if (ch == '\"') out += "\"\""; else out += ch; }
                return out + "\"";
            };
            auto escHtml = [](const std::string& value) {
                std::string out;
                for (char ch : value) {
                    if (ch == '&') out += "&amp;"; else if (ch == '<') out += "&lt;";
                    else if (ch == '>') out += "&gt;"; else if (ch == '\"') out += "&quot;";
                    else out += ch;
                }
                return out;
            };
            std::string body, mime, ext;
            if (fmt == "csv") {
                body = "\xEF\xBB\xBFscene,time,sender,user_id,content\r\n";
                for (const auto& line : lines)
                    body += escCsv(scene(line.groupId)) + "," + escCsv(logsvc::slashTime(line.msg.createdAt)) + "," + escCsv(line.msg.sender) + "," + escCsv(line.msg.userId) + "," + escCsv(line.msg.content) + "\r\n";
                mime = "text/csv"; ext = "csv";
            } else if (fmt == "html") {
                body = "<!DOCTYPE html><html lang=\"zh\"><head><meta charset=\"utf-8\"><title>" + escHtml(gameName.empty() ? code : gameName) + "</title>"
                    "<style>body{font-family:system-ui,sans-serif;max-width:820px;margin:24px auto;padding:0 16px;color:#222}.msg{margin:8px 0;padding:8px 12px;border-radius:8px;background:#f5f5f7}.scene{font-size:12px;color:#6d28d9;font-weight:600}.meta{font-size:12px;color:#888}.content{white-space:pre-wrap;margin-top:2px}</style></head><body><h2>Dice!Next 跨团日志" + (gameName.empty() ? "" : "：" + escHtml(gameName)) + "</h2><p>团号：" + escHtml(code) + "</p>";
                for (const auto& line : lines) body += "<div class=\"msg\"><div class=\"scene\">〔场景：" + escHtml(scene(line.groupId)) + "〕</div><div class=\"meta\">" + escHtml(line.msg.sender) + "(" + escHtml(line.msg.userId) + ") " + escHtml(logsvc::slashTime(line.msg.createdAt)) + "</div><div class=\"content\">" + escHtml(line.msg.content) + "</div></div>";
                body += "</body></html>"; mime = "text/html"; ext = "html";
            } else {
                body = "Dice!Next 跨团日志" + (gameName.empty() ? "" : "：" + gameName) + "\n团号：" + code + "\n\n";
                for (const auto& line : lines) {
                    body += "〔场景：" + scene(line.groupId) + "〕\n";
                    body += line.msg.sender + "(" + line.msg.userId + ") " + logsvc::slashTime(line.msg.createdAt) + "\n";
                    body += line.msg.content + "\n\n";
                }
                mime = "text/plain"; ext = "txt";
            }
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeString(mime + "; charset=utf-8");
            resp->addHeader("Content-Disposition", "attachment; filename=\"cross_game_" + code + "." + ext + "\"");
            resp->setBody(std::move(body)); cb(resp);
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // POST /api/game-sessions/{code}/upload {groupNames:{groupId: displayName}}
    // 跨团日志没有实体 logId，直接将按时间合并后的内容编码为当前日志站协议并上传。
    app.registerHandler("/api/game-sessions/{1}/upload", [lst, &adapterMgr, &cfg](Req req, CB&& cb, const std::string& code) {
        try {
            J groupNames = J::object();
            try { auto payload = J::parse(req->body(), nullptr, false); if (payload.is_object() && payload["groupNames"].is_object()) groupNames = payload["groupNames"]; } catch (...) {}
            struct Line { GameLogMessageRow msg; std::string groupId; int order = 0; };
            std::vector<Line> lines; std::string gameName;
            for (const auto& log : lst->get_all<GameLogRow>()) {
                try {
                    auto meta = J::parse(log.customRules, nullptr, false);
                    if (!meta.is_object() || meta.value("gameCode", "") != code) continue;
                    if (gameName.empty()) gameName = meta.value("gameName", "");
                } catch (...) { continue; }
                auto msgs = lst->get_all<GameLogMessageRow>(orm::where(orm::c(&GameLogMessageRow::logId) == log.id), orm::order_by(&GameLogMessageRow::id).asc());
                for (auto& msg : msgs) lines.push_back(Line{std::move(msg), log.groupId, log.id});
            }
            if (lines.empty()) { jsonReply(fail("no logs for game code"), std::move(cb)); return; }
            std::sort(lines.begin(), lines.end(), [](const Line& a, const Line& b) {
                if (a.msg.createdAt != b.msg.createdAt) return a.msg.createdAt < b.msg.createdAt;
                if (a.order != b.order) return a.order < b.order;
                return a.msg.id < b.msg.id;
            });
            auto scene = [&](const std::string& groupId) {
                std::string s = (groupNames.contains(groupId) && groupNames[groupId].is_string()) ? groupNames[groupId].get<std::string>() : ("群 " + groupId);
                for (char& ch : s) { if (ch == '<') ch = '('; else if (ch == '>') ch = ')'; else if (ch == '\r' || ch == '\n') ch = ' '; }
                return s;
            };
            std::string selfId;
            for (auto& adapter : adapterMgr.allAdapters()) if (adapter && adapter->isConnected()) { selfId = adapter->getLoginId(); break; }
            std::string text = "Dice!Next 跨团日志" + (gameName.empty() ? "" : "：" + gameName) + "\n团号：" + code + "\n\n";
            J items = J::array(); std::vector<parquetw::LogRow> parquetRows; long long index = 0;
            for (const auto& line : lines) {
                const std::string sceneName = scene(line.groupId);
                const std::string content = "〔场景：" + sceneName + "〕\n" + line.msg.content;
                const std::string uid = line.msg.userId.empty() ? std::string("0") : line.msg.userId;
                text += "〔场景：" + sceneName + "〕\n" + line.msg.sender + "(" + uid + ") " + logsvc::slashTime(line.msg.createdAt) + "\n" + line.msg.content + "\n\n";
                items.push_back(logsvc::sealItem(++index, line.msg, content, selfId));
                parquetRows.push_back(logsvc::sealRow(index, line.msg, content, selfId));
            }
            const std::string name = gameName.empty() ? ("跨团日志 " + code) : ("跨团日志：" + gameName);
            const std::string groupId = "cross-" + code;
            const std::string url = logsvc::uploadUrl(cfg);
            auto cbp = std::make_shared<CB>(std::move(cb));
            auto onDone = [cbp](bool success, std::string result) {
                if (success) jsonReply(ok(J{{"url", result}}), std::move(*cbp));
                else jsonReply(fail(result), std::move(*cbp));
            };
            const std::string format = logsvc::uploadFormat(cfg);
            if (format == "legacy") logsvc::upload(url, name, logsvc::makeUniformId(groupId), text, std::move(onDone));
            else if (format == "seal_v105") logsvc::uploadSealV105(url, name, groupId, parquetw::buildLogParquet(parquetRows), std::move(onDone));
            else if (format == "dicenext") logsvc::uploadDiceNext(url, name, groupId, logsvc::packDiceNextItems(std::move(items)), std::move(onDone));
            else logsvc::uploadSeal(url, name, groupId, std::move(items), std::move(onDone));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // ── Sessions POST ─────────────────────────────────────────
    app.registerHandler("/api/logs", [lst](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            GameLogRow s;
            s.groupId = j.value("groupId", "");
            s.gmId = j.value("gmId", "");
            s.status = 0;
            s.createdAt = utils::nowIso8601();
            s.id = lst->insert(s);
            jsonReply(ok(J{{"id", s.id}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // GET /api/logs/{id}/items?after=<编号> — 面板预览用：逐条消息；进行中的日志带 after 只取新消息。
    app.registerHandler("/api/logs/{1}/items", [lst, groupNamesFor, logSelfIds, afterParameter](Req req, CB&& cb, const std::string& idText) {
        try {
            const int id = std::stoi(idText);
            GameLogRow log;
            try { log = lst->get<GameLogRow>(id); } catch (...) { jsonReply(fail("not found"), std::move(cb)); return; }
            const auto names = groupNamesFor({log.groupId});
            J data = log_preview::summary(*lst, {id});
            data["name"] = log.name.empty() ? "log" + std::to_string(id) : log.name;
            data["groupName"] = names.empty() ? log.groupId : names.begin()->second;
            data["active"] = log.status == 0;
            data["items"] = log_preview::items(*lst, {id}, afterParameter(req), logSelfIds());
            jsonReply(ok(data), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // GET /api/logs/image-keys — 预览 QQ 图床图片所需的临时密钥；取不到时为空对象。
    app.registerHandler("/api/logs/image-keys", [](Req, CB&& cb) {
        std::thread([cb = std::make_shared<CB>(std::move(cb))] {
            J keys = J::object();
            try { keys = log_preview::imageKeys(); } catch (...) {}
            drogon::app().getLoop()->queueInLoop([cb, keys = std::move(keys)] { jsonReply(ok(keys), std::move(*cb)); });
        }).detach();
    }, {drogon::Get});

    // GET /api/logs/{id}/export?format=txt|csv — download the transcript.
    app.registerHandler("/api/logs/{1}/export",
        [lst, &db, &cfg](Req req, CB&& cb, const std::string& idStr0) {
        try {
            int id = std::stoi(idStr0);
            GameLogRow log;
            try { log = lst->get<GameLogRow>(id); } catch (...) { jsonReply(fail("not found"), std::move(cb)); return; }
            auto msgs = lst->get_all<GameLogMessageRow>(
                orm::where(orm::c(&GameLogMessageRow::logId) == id),
                orm::order_by(&GameLogMessageRow::id).asc());
            std::string fmt = req->getParameter("format");
            std::string logName = log.name.empty() ? ("log" + std::to_string(id)) : log.name;
            std::string body, mime, ext;
            if (fmt == "csv") {
                // CSV (opens in Excel). Quote fields, double internal quotes. BOM for Excel.
                auto esc = [](std::string s) {
                    std::string o = "\""; for (char c : s) { if (c == '"') o += "\"\""; else o += c; } o += "\""; return o;
                };
                body = "\xEF\xBB\xBF";   // UTF-8 BOM so Excel reads Chinese
                body += "time,sender,content\r\n";
                for (auto& m : msgs) body += esc(logsvc::slashTime(m.createdAt)) + "," + esc(m.sender) + "," + esc(logsvc::transcriptContent(m, &cfg)) + "\r\n";
                mime = "text/csv"; ext = "csv";
            } else if (fmt == "html") {
                // 自包含网页（带图）。渲染在 logsvc::renderHtml（与 .log type html
                // 的群文件上传共用，）。
                body = logsvc::renderHtml(db, id); mime = "text/html"; ext = "html";
            } else {
                // TXT: identical to what we upload to the log site (renderSealdice),
                // so the downloaded file matches the online transcript byte-for-byte.
                body = logsvc::renderSealdice(db, id, &cfg);   // 图片→稳定图床 URL
                mime = "text/plain"; ext = "txt";
            }
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeString(mime + "; charset=utf-8");
            // 按新版命名规则 q_<群号>_<日志名>.<ext>（原来固定 log_<id>.<ext>）。
            // 中文名走 RFC 5987 filename*，ASCII 回退避免旧客户端乱码。
            auto safe = [](std::string s) {
                for (char& c : s) if (c=='/'||c=='\\'||c==':'||c=='*'||c=='?'||c=='"'||c=='<'||c=='>'||c=='|'||(unsigned char)c<0x20) c='_';
                return s;
            };
            std::string downloadName = "q_" + safe(log.groupId) + "_" + safe(logName) + "." + ext;
            auto pct = [](const std::string& s) {
                static const char* hex = "0123456789ABCDEF"; std::string o;
                for (unsigned char c : s) {
                    bool un = (c>='0'&&c<='9')||(c>='A'&&c<='Z')||(c>='a'&&c<='z')||c=='.'||c=='-'||c=='_';
                    if (un) o += (char)c; else { o += '%'; o += hex[c>>4]; o += hex[c&15]; }
                }
                return o;
            };
            std::string ascii;
            for (char c : downloadName) ascii += ((unsigned char)c>=0x20 && (unsigned char)c<0x80 && c!='"' && c!='\\') ? c : '_';
            resp->addHeader("Content-Disposition",
                "attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" + pct(downloadName));
            resp->setBody(body);
            cb(resp);
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // GET /api/logs/images/{file} — 服务落地的日志图片（local 图床模式 + 预览）。
    app.registerHandler("/api/logs/images/{1}",
        [](Req, CB&& cb, std::string file) {
            // 仅取 basename，防路径穿越。
            if (auto p = file.find_last_of("/\\"); p != std::string::npos) file = file.substr(p + 1);
            std::filesystem::path path = image_resources::cacheDirectory("log") / image_resources::fromUtf8(file);
            bool tombstone = false;
            if (auto resources = image_resources::current()) {if (auto managed = resources->resolve("/api/logs/images/" + file)) path = *managed;else tombstone = resources->known("/api/logs/images/" + file);}
            if (!tombstone && !std::filesystem::exists(path)) path = std::filesystem::path("data/logs/images") / image_resources::fromUtf8(file);
            std::error_code ec;
            if (tombstone || file.empty() || file.find("..") != std::string::npos || !std::filesystem::exists(path, ec)) {
                auto r = drogon::HttpResponse::newHttpResponse();
                r->setStatusCode(drogon::k404NotFound); r->setBody("not found"); cb(r); return;
            }
            std::ifstream f(path, std::ios::binary);
            std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            std::string mime = "image/jpeg";
            if (file.size() > 4 && file.substr(file.size() - 4) == ".png") mime = "image/png";
            else if (file.size() > 4 && file.substr(file.size() - 4) == ".gif") mime = "image/gif";
            else if (file.size() > 4 && file.substr(file.size() - 4) == ".svg") mime = "image/svg+xml";
            else if (file.size() > 5 && file.substr(file.size() - 5) == ".webp") mime = "image/webp";
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeString(mime);
            resp->setBody(std::move(bytes));
            cb(resp);
        }, {drogon::Get});

    // GET /api/chat/recent?limit=N&adapterAccount=<适配器 id>
    // 每个群聊 / 私聊的最后一条消息，最近的会话在前，另附各会话近期入站消息的时间
    // （客户端据此数未读）。供客户端「活跃」会话列表。带 adapterAccount 时，该账号
    // 所在平台的会话只看这个账号收发的消息（两个骰娘同群时不重复计）。
    // 来源：内存聊天窗口 + chat.db 最近 3000 条（按主键区间读取，数据再多也只扫这一段；
    // 更早无消息的会话本来就不算活跃）。
    app.registerHandler("/api/chat/recent", [&db, &adapterMgr](Req req, CB&& cb) {
        try {
            size_t limit = 100;
            if (const auto raw = req->getParameter("limit"); !raw.empty()) {
                try { limit = static_cast<size_t>(std::clamp(std::stol(raw), 1L, 500L)); } catch (...) {}
            }
            const std::string account = req->getParameter("adapterAccount");
            std::string accountPlatform;
            if (!account.empty())
                if (auto adapter = adapterMgr.getAdapter(account)) accountPlatform = adapter->platform();
            chat_recent::Collector recent(accountPlatform.empty() ? std::string() : account, accountPlatform);
            for (const auto& line : GroupChatLog::instance().snapshot()) {
                chat_recent::Entry e;
                if (!chat_recent::splitKey(line.value("key", std::string()), e.platform, e.scope)) continue;
                e.sender = line.value("sender", std::string());
                e.userId = line.value("userId", std::string());
                e.content = line.value("content", std::string());
                e.self = line.value("self", false);
                e.recalled = line.value("recalled", false);
                e.time = line.value("time", int64_t{0});
                e.order = line.value("id", int64_t{0});
                e.msgId = line.value("msgId", std::string());
                e.adapterId = line.value("adapterId", std::string());
                recent.offer(std::move(e));
            }
            if (auto* cst = db.getChatStorage()) {
                try {
                    constexpr int64_t kWindow = 3000;
                    const auto newest = cst->max(&ChatMsgRow::id);
                    const int64_t floor = newest ? *newest - kWindow : 0;
                    for (auto& r : cst->get_all<ChatMsgRow>(orm::where(orm::c(&ChatMsgRow::id) > floor))) {
                        recent.offer({r.platform, r.groupId, r.sender, r.userId, r.content,
                                      r.self != 0, r.recalled != 0, r.time, r.id, r.adapterId, r.msgId});
                    }
                } catch (...) {}
            }
            jsonReply(ok(recent.json(limit)), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // GET /api/chat/images/{file} — 服务模拟聊天缓存的入站图片（NTQQ 图收到时
    // 已下到本地，避免网页直连 QQ 图床 rkey 失效 400）。与 logs/images、assets 分开目录。
    app.registerHandler("/api/chat/images/{1}",
        [](Req, CB&& cb, std::string file) {
            if (auto p = file.find_last_of("/\\"); p != std::string::npos) file = file.substr(p + 1);
            std::filesystem::path path = image_resources::cacheDirectory("chat") / image_resources::fromUtf8(file);
            bool tombstone = false;
            if (auto resources = image_resources::current()) {if (auto managed = resources->resolve("/api/chat/images/" + file)) path = *managed;else tombstone = resources->known("/api/chat/images/" + file);}
            if (!tombstone && !std::filesystem::exists(path)) path = std::filesystem::path("data/chat/images") / image_resources::fromUtf8(file);
            std::error_code ec;
            if (tombstone || file.empty() || file.find("..") != std::string::npos || !std::filesystem::exists(path, ec)) {
                auto r = drogon::HttpResponse::newHttpResponse();
                r->setStatusCode(drogon::k404NotFound); r->setBody("not found"); cb(r); return;
            }
            std::ifstream f(path, std::ios::binary);
            std::string bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            std::string mime = "image/jpeg";
            if (file.size() > 4 && file.substr(file.size() - 4) == ".png") mime = "image/png";
            else if (file.size() > 4 && file.substr(file.size() - 4) == ".gif") mime = "image/gif";
            else if (file.size() > 5 && file.substr(file.size() - 5) == ".jpeg") mime = "image/jpeg";
            else if (file.size() > 5 && file.substr(file.size() - 5) == ".webp") mime = "image/webp";
            else if (file.size() > 4 && file.substr(file.size() - 4) == ".bmp") mime = "image/bmp";
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeString(mime);
            resp->setBody(std::move(bytes));
            cb(resp);
        }, {drogon::Get});

    // POST /api/logs/{id}/upload — render + upload to the log site, return {url}.
    app.registerHandler("/api/logs/{1}/upload",
        [&adapterMgr, &db, &cfg](Req, CB&& cb, const std::string& idStr0) {
        try {
            int id = std::stoi(idStr0);
            GameLogRow log;
            try { log = db.getLogStorage()->get<GameLogRow>(id); }
            catch (...) { jsonReply(fail("not found"), std::move(cb)); return; }
            std::string name = log.name.empty() ? ("log" + std::to_string(id)) : log.name;
            std::string url = logsvc::uploadUrl(cfg);
            auto cbp = std::make_shared<CB>(std::move(cb));
            auto onDone = [cbp](bool success, std::string res) {
                if (success) jsonReply(ok(J{{"url", res}}), std::move(*cbp));
                else jsonReply(fail(res), std::move(*cbp));
            };
            // 与 .log 指令一致，按 logsite_format 选协议。原来群管理上传固定走旧
            // POST 仅用于旧端点；默认端点使用 PUT。
            std::string fmt = logsvc::uploadFormat(cfg);
            std::string selfId;   // isDice 染色：取任一已连适配器
            for (auto& a : adapterMgr.allAdapters()) if (a && a->isConnected()) { selfId = a->getLoginId(); break; }
            if (fmt == "legacy") {
                std::string txt = logsvc::renderSealdice(db, id, &cfg);   // 图片→稳定图床 URL
                if (txt.empty()) { jsonReply(fail("empty log"), std::move(*cbp)); return; }
                logsvc::upload(url, name, logsvc::makeUniformId(log.groupId), txt, std::move(onDone));
            } else if (fmt == "seal_v105") {
                // PUT Parquet(zstd) 列式文件。
                logsvc::uploadSealV105(url, name, log.groupId,
                    logsvc::renderSealParquet(db, id, &cfg, selfId), std::move(onDone));
            } else if (fmt == "dicenext") {
                // DiceNext 专属：PUT zstd 压缩的 items JSON。
                logsvc::uploadDiceNext(url, name, log.groupId,
                    logsvc::renderDiceNextData(db, id, &cfg, selfId), std::move(onDone));
            } else {
                // 默认使用 PUT zlib 压缩的 items JSON。
                logsvc::uploadSeal(url, name, log.groupId,
                    logsvc::renderSealItems(db, id, &cfg, selfId), std::move(onDone));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // DELETE /api/logs/{id} — remove a log, its messages, AND its cached local images
    // （落地的图片命名为 log<id>_<时间>_<序>.<ext>，按前缀清理；不污染其它日志的图片）。
    app.registerHandler("/api/logs/{1}",
        [st, lst](Req, CB&& cb, const std::string& idStr0) {
        try {
            int id = std::stoi(idStr0);
            try { (void)lst->get<GameLogRow>(id); }
            catch (...) { jsonReply(fail("not found"), std::move(cb)); return; }

            // WebUI 可以删除正在记录的日志；同步清掉各帐号及旧共享层中的激活引用，
            // 避免后续消息继续写入已经不存在的日志。
            const std::string idText = std::to_string(id);
            for (auto row : st->get_all<GroupAccountSettingRow>(orm::where(
                     orm::c(&GroupAccountSettingRow::key) == std::string("activeLog") and
                     orm::c(&GroupAccountSettingRow::value) == idText))) {
                auto names = st->get_all<GroupAccountSettingRow>(orm::where(
                    orm::c(&GroupAccountSettingRow::adapterId) == row.adapterId and
                    orm::c(&GroupAccountSettingRow::groupId) == row.groupId and
                    orm::c(&GroupAccountSettingRow::key) == std::string("activeLogName")));
                for (auto name : names) { name.value.clear(); st->update(name); }
                row.value.clear(); st->update(row);
            }
            for (auto row : st->get_all<GroupSettingRow>(orm::where(
                     orm::c(&GroupSettingRow::key) == std::string("activeLog") and
                     orm::c(&GroupSettingRow::value) == idText))) {
                auto names = st->get_all<GroupSettingRow>(orm::where(
                    orm::c(&GroupSettingRow::platform) == row.platform and
                    orm::c(&GroupSettingRow::groupId) == row.groupId and
                    orm::c(&GroupSettingRow::key) == std::string("activeLogName")));
                for (auto name : names) { name.value.clear(); st->update(name); }
                row.value.clear(); st->update(row);
            }
            lst->remove_all<GameLogMessageRow>(orm::where(orm::c(&GameLogMessageRow::logId) == id));
            lst->remove_all<GameLogRow>(orm::where(orm::c(&GameLogRow::id) == id));
            // 同步删掉本群保存到本地的日志图片缓存（开启「保存日志图片」时才有）。
            namespace fs = std::filesystem; std::error_code ec;
            int imgRemoved = 0;
            const std::string prefix = "log" + std::to_string(id) + "_";   // 末尾下划线避免 log1_ 误伤 log11_
            for (const auto& dir : {image_resources::cacheDirectory("log"), std::filesystem::path("data/logs/images"), std::filesystem::path("../data/logs/images")}) {
                if (!fs::is_directory(dir, ec)) continue;
                for (const auto& e : fs::directory_iterator(dir, ec)) {
                    if (!e.is_regular_file(ec)) continue;
                    if (dnx_u8str(e.path().filename()).rfind(prefix, 0) == 0) {
                        std::error_code de; if (fs::remove(e.path(), de) && !de) ++imgRemoved;
                    }
                }
                // Also remove migration compatibility copies of this log only.
            }
            jsonReply(ok(J{{"imagesRemoved", imgRemoved}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Delete});

    // ── Local aggregate statistics ─────────────────────────────
    app.registerHandler("/api/statistics/overview", [st, &adapterMgr](Req req, CB&& cb) {
        try {
            const auto range = statistics::dateRange(req->getParameter("days"), req->getParameter("period"),
                req->getParameter("from"), req->getParameter("to"), std::chrono::system_clock::now(),
                utils::effectiveTimezoneOffsetMinutes());
            const auto& dates = range.dates;
            const int days = static_cast<int>(dates.size());
            const auto& firstDay = dates.front();
            const auto& lastDay = dates.back();
            const std::string platformFilter = req->getParameter("platform");
            const std::string adapterFilter = req->getParameter("adapter");
            std::string onlineGranularity = req->getParameter("granularity");
            if (onlineGranularity != "5m" && onlineGranularity != "1h"
                && onlineGranularity != "6h" && onlineGranularity != "1d")
                onlineGranularity = "1h";
            if (days > 7 && onlineGranularity == "5m") onlineGranularity = "1h";
            const int onlineBucketMinutes = onlineGranularity == "5m" ? 5
                : onlineGranularity == "1h" ? 60 : onlineGranularity == "6h" ? 360 : 1440;
            const bool scopedFilter = !platformFilter.empty() || !adapterFilter.empty();
            auto matchesScope = [&](const std::string& platform, const std::string& adapterId) {
                return (platformFilter.empty() || platform == platformFilter)
                    && (adapterFilter.empty() || adapterId == adapterFilter);
            };

            struct DailyCount { long long commands = 0; long long rolls = 0; };
            std::map<std::string, DailyCount> daily;
            for (const auto& day : dates) daily[day];
            std::array<long long, 24> commandHours{};
            std::array<long long, 24> rollHours{};

            struct UserAggregate {
                std::string nickname;
                std::string userId;
                std::string platform;
                long long commands = 0;
                std::string lastDay;
                int lastHour = 0;
            };
            struct GroupAggregate {
                std::string groupId;
                std::string platform;
                long long commands = 0;
                long long rolls = 0;
                std::set<std::string> users;
                std::string lastDay;
                int lastHour = 0;
            };
            std::map<std::string, UserAggregate> userAggregates;
            std::map<std::string, GroupAggregate> groupAggregates;
            std::map<std::string, long long> commandCounts;
            std::map<std::string, DailyCount> platformTotals;
            std::map<std::string, DailyCount> adapterTotals;
            std::map<int, std::map<int, long long>> faceCounts;
            J checkResults{{"crit", 0LL}, {"extreme", 0LL}, {"hard", 0LL},
                           {"regular", 0LL}, {"fail", 0LL}, {"fumble", 0LL}};

            auto scopedRows = st->get_all<UsageScopeRow>(orm::where(
                orm::c(&UsageScopeRow::day) >= firstDay and orm::c(&UsageScopeRow::day) <= lastDay));
            const bool scopedCollectionStarted = st->count<UsageScopeRow>() > 0;
            std::set<std::string> knownPlatforms;
            for (const auto& row : scopedRows) {
                if (!row.platform.empty()) knownPlatforms.insert(row.platform);
                if (!matchesScope(row.platform, row.adapterId)) continue;
                platformTotals[row.platform].commands += row.commandCount;
                platformTotals[row.platform].rolls += row.rollCount;
                adapterTotals[row.adapterId].commands += row.commandCount;
                adapterTotals[row.adapterId].rolls += row.rollCount;
                if (scopedFilter && row.day >= firstDay && daily.count(row.day)) {
                    daily[row.day].commands += row.commandCount;
                    daily[row.day].rolls += row.rollCount;
                    if (row.hour >= 0 && row.hour < 24) {
                        commandHours[static_cast<std::size_t>(row.hour)] += row.commandCount;
                        rollHours[static_cast<std::size_t>(row.hour)] += row.rollCount;
                    }
                }
                if (row.commandCount > 0 && !row.userId.empty()) {
                    const std::string key = row.platform + "\x1f" + row.userId;
                    auto& user = userAggregates[key];
                    user.userId = row.userId; user.platform = row.platform;
                    if (!row.userName.empty()) user.nickname = row.userName;
                    user.commands += row.commandCount;
                    if (row.day > user.lastDay || (row.day == user.lastDay && row.hour > user.lastHour)) {
                        user.lastDay = row.day; user.lastHour = row.hour;
                    }
                }
                if (!row.groupId.empty() && (row.commandCount > 0 || row.rollCount > 0)) {
                    const std::string key = row.platform + "\x1f" + row.groupId;
                    auto& group = groupAggregates[key];
                    group.groupId = row.groupId; group.platform = row.platform;
                    group.commands += row.commandCount; group.rolls += row.rollCount;
                    if (row.commandCount > 0 && !row.userId.empty()) group.users.insert(row.userId);
                    if (row.day > group.lastDay || (row.day == group.lastDay && row.hour > group.lastHour)) {
                        group.lastDay = row.day; group.lastHour = row.hour;
                    }
                }
                if (row.commandCount > 0)
                    commandCounts[row.command.empty() ? std::string("other") : row.command] += row.commandCount;
                checkResults["crit"] = checkResults["crit"].get<long long>() + row.crit;
                checkResults["extreme"] = checkResults["extreme"].get<long long>() + row.extreme;
                checkResults["hard"] = checkResults["hard"].get<long long>() + row.hard;
                checkResults["regular"] = checkResults["regular"].get<long long>() + row.regular;
                checkResults["fail"] = checkResults["fail"].get<long long>() + row.fail;
                checkResults["fumble"] = checkResults["fumble"].get<long long>() + row.fumble;
            }

            // The original global hourly table contains historical data from
            // before scoped collection existed. Use it only for the all-platform
            // view, avoiding double-counting the new scoped rows.
            if (!scopedFilter) {
                for (const auto& row : st->get_all<UsageHourRow>(orm::where(
                         orm::c(&UsageHourRow::day) >= firstDay and orm::c(&UsageHourRow::day) <= lastDay))) {
                    if (!daily.count(row.day) || row.hour < 0 || row.hour > 23) continue;
                    daily[row.day].commands += row.commandCount;
                    daily[row.day].rolls += row.rollCount;
                    commandHours[static_cast<std::size_t>(row.hour)] += row.commandCount;
                    rollHours[static_cast<std::size_t>(row.hour)] += row.rollCount;
                }
            }

            auto scopedFaces = st->get_all<ScopedDiceFaceStatRow>(orm::where(
                orm::c(&ScopedDiceFaceStatRow::day) >= firstDay and orm::c(&ScopedDiceFaceStatRow::day) <= lastDay));
            for (const auto& row : scopedFaces)
                if (matchesScope(row.platform, row.adapterId) && row.sides >= 2
                    && row.face >= 1 && row.face <= row.sides)
                    faceCounts[row.sides][row.face] += row.count;
            std::map<std::string, std::string> groupNames;
            for (const auto& row : st->get_all<GroupSettingRow>())
                if (row.key == "name" && !row.value.empty())
                    groupNames[row.platform + "\x1f" + row.groupId] = row.value;

            std::vector<UserAggregate> rankedUsers;
            for (const auto& [_, user] : userAggregates) rankedUsers.push_back(user);
            std::sort(rankedUsers.begin(), rankedUsers.end(), [](const auto& a, const auto& b) {
                return a.commands > b.commands;
            });
            J topUsers = J::array();
            for (std::size_t i = 0; i < rankedUsers.size() && i < 10; ++i) {
                const auto& user = rankedUsers[i];
                topUsers.push_back(J{{"nickname", user.nickname}, {"user_id", user.userId},
                    {"platform", user.platform}, {"command_count", user.commands},
                    {"last_command_at", user.lastDay}});
            }

            std::vector<GroupAggregate> rankedGroups;
            for (const auto& [_, group] : groupAggregates) rankedGroups.push_back(group);
            std::sort(rankedGroups.begin(), rankedGroups.end(), [](const auto& a, const auto& b) {
                return a.commands > b.commands;
            });
            J topGroups = J::array();
            for (std::size_t i = 0; i < rankedGroups.size() && i < 10; ++i) {
                const auto& group = rankedGroups[i];
                const std::string key = group.platform + "\x1f" + group.groupId;
                topGroups.push_back(J{{"name", groupNames.count(key) ? groupNames[key] : group.groupId},
                    {"group_id", group.groupId}, {"platform", group.platform},
                    {"command_count", group.commands}, {"roll_count", group.rolls},
                    {"active_users", group.users.size()}, {"last_command_at", group.lastDay}});
            }

            std::vector<std::pair<std::string, long long>> rankedCommands(
                commandCounts.begin(), commandCounts.end());
            std::sort(rankedCommands.begin(), rankedCommands.end(), [](const auto& a, const auto& b) {
                return a.second > b.second;
            });
            J commandDistribution = J::array();
            for (std::size_t i = 0; i < rankedCommands.size() && i < 10; ++i)
                commandDistribution.push_back(J{{"command", rankedCommands[i].first},
                                                {"count", rankedCommands[i].second}});

            J diceFaces = J::array();
            for (const auto& [sides, faces] : faceCounts) {
                J faceArray = J::array();
                long long subtotal = 0;
                for (const auto& [face, count] : faces) {
                    faceArray.push_back(J{{"face", face}, {"count", count}});
                    subtotal += count;
                }
                diceFaces.push_back(J{{"sides", sides}, {"total", subtotal}, {"faces", faceArray}});
            }

            J dailyUsage = J::array();
            long long totalCommands = 0, totalRolls = 0;
            for (const auto& day : dates) {
                const auto value = daily[day];
                totalCommands += value.commands; totalRolls += value.rolls;
                dailyUsage.push_back(J{{"date", day}, {"commands", value.commands}, {"rolls", value.rolls}});
            }
            J hours = J::array();
            for (int hour = 0; hour < 24; ++hour)
                hours.push_back(J{{"hour", hour}, {"commands", commandHours[hour]},
                                  {"rolls", rollHours[hour]}});

            J adapterOptions = J::array();
            std::map<std::string, AdapterPtr> runtimeAdapters;
            int adapterTotal = 0, adapterOnline = 0;
            for (const auto& adapter : adapterMgr.allAdapters()) {
                runtimeAdapters[adapter->id()] = adapter;
                knownPlatforms.insert(adapter->platform());
                adapterOptions.push_back(J{{"id", adapter->id()}, {"name", adapter->name()},
                    {"platform", adapter->platform()}, {"connected", adapter->isConnected()}});
                if (matchesScope(adapter->platform(), adapter->id())) {
                    ++adapterTotal;
                    if (adapter->isConnected()) ++adapterOnline;
                }
            }
            J platformOptions = J::array();
            for (const auto& platform : knownPlatforms) platformOptions.push_back(platform);

            struct ScopeComparisonRow {
                std::string id;
                std::string name;
                std::string platform;
                long long commands = 0;
                long long rolls = 0;
            };
            std::vector<ScopeComparisonRow> comparisonRows;
            if (!scopedFilter) {
                for (const auto& [platform, totals] : platformTotals)
                    if (!platform.empty()) comparisonRows.push_back(
                        {platform, platform, platform, totals.commands, totals.rolls});
            } else {
                for (const auto& [adapterId, totals] : adapterTotals) {
                    auto it = runtimeAdapters.find(adapterId);
                    const std::string platform = it == runtimeAdapters.end() ? platformFilter : it->second->platform();
                    const std::string name = it == runtimeAdapters.end() ? adapterId : it->second->name();
                    comparisonRows.push_back({adapterId, name, platform, totals.commands, totals.rolls});
                }
            }
            std::sort(comparisonRows.begin(), comparisonRows.end(), [](const auto& a, const auto& b) {
                return a.commands > b.commands;
            });
            J scopeComparison = J::array();
            for (const auto& row : comparisonRows)
                scopeComparison.push_back(J{{"id", row.id}, {"name", row.name}, {"platform", row.platform},
                    {"commands", row.commands}, {"rolls", row.rolls}});

            std::map<std::string, std::pair<long long, long long>> adapterSamples;
            std::map<std::string, std::pair<int, int>> scopedOnlineSamples;
            for (const auto& row : st->get_all<AdapterOnlineSampleRow>(orm::where(
                     orm::c(&AdapterOnlineSampleRow::sampledAt) >= range.sampleFrom and orm::c(&AdapterOnlineSampleRow::sampledAt) < range.sampleUntil))) {
                if (!matchesScope(row.platform, row.adapterId)) continue;
                auto& aggregate = adapterSamples[row.adapterId];
                aggregate.first += row.connected ? 1 : 0;
                ++aggregate.second;
                auto& sample = scopedOnlineSamples[row.sampledAt];
                sample.first += row.connected ? 1 : 0;
                ++sample.second;
            }

            J availability = J::array();
            long long availabilityOnline = 0, availabilityTotal = 0;
            for (const auto& [id, adapter] : runtimeAdapters) {
                if (!matchesScope(adapter->platform(), id)) continue;
                const auto sample = adapterSamples[id];
                const double rate = sample.second > 0
                    ? static_cast<double>(sample.first) * 100.0 / static_cast<double>(sample.second)
                    : (adapter->isConnected() ? 100.0 : 0.0);
                if (scopedFilter) {
                    availabilityOnline += sample.first;
                    availabilityTotal += sample.second;
                }
                availability.push_back(J{{"id", id}, {"name", adapter->name()},
                    {"platform", adapter->platform()}, {"connected", adapter->isConnected()},
                    {"uptime_percent", rate}, {"samples", sample.second}});
            }

            struct OnlineBucket {
                int onlineCount = 0;
                int totalCount = 0;
                bool initialized = false;
            };
            auto onlineBucketKey = [&](const std::string& sampledAt) {
                if (sampledAt.size() < 16 || sampledAt[4] != '-' || sampledAt[7] != '-'
                    || sampledAt[10] != 'T' || sampledAt[13] != ':'
                    || !std::isdigit(static_cast<unsigned char>(sampledAt[11]))
                    || !std::isdigit(static_cast<unsigned char>(sampledAt[12]))
                    || !std::isdigit(static_cast<unsigned char>(sampledAt[14]))
                    || !std::isdigit(static_cast<unsigned char>(sampledAt[15]))) return sampledAt;
                const std::string day = sampledAt.substr(0, 10);
                if (onlineBucketMinutes >= 1440) return day + "T00:00:00Z";
                const int hour = (sampledAt[11] - '0') * 10 + (sampledAt[12] - '0');
                const int minute = (sampledAt[14] - '0') * 10 + (sampledAt[15] - '0');
                const int bucket = ((hour * 60 + minute) / onlineBucketMinutes) * onlineBucketMinutes;
                auto twoDigits = [](int value) {
                    return std::string(value < 10 ? "0" : "") + std::to_string(value);
                };
                return day + "T" + twoDigits(bucket / 60) + ":" + twoDigits(bucket % 60) + ":00Z";
            };
            std::map<std::string, OnlineBucket> onlineBuckets;
            auto addOnlineSample = [&](const std::string& sampledAt, int onlineCount, int totalCount) {
                auto& bucket = onlineBuckets[onlineBucketKey(sampledAt)];
                if (!bucket.initialized) {
                    bucket.onlineCount = onlineCount;
                    bucket.totalCount = totalCount;
                    bucket.initialized = true;
                } else {
                    // A larger bucket keeps its worst observed state so a short
                    // outage is still visible instead of being averaged away.
                    if (onlineCount < bucket.onlineCount) bucket.onlineCount = onlineCount;
                    if (totalCount > bucket.totalCount) bucket.totalCount = totalCount;
                }
            };

            if (scopedFilter) {
                for (const auto& [sampledAt, value] : scopedOnlineSamples)
                    addOnlineSample(sampledAt, value.first, value.second);
            } else {
                auto samples = st->get_all<OnlineSampleRow>(
                    orm::where(orm::c(&OnlineSampleRow::sampledAt) >= range.sampleFrom and orm::c(&OnlineSampleRow::sampledAt) < range.sampleUntil),
                    orm::order_by(&OnlineSampleRow::sampledAt).desc());
                std::reverse(samples.begin(), samples.end());
                for (const auto& row : samples) {
                    addOnlineSample(row.sampledAt, row.onlineCount, row.totalCount);
                    availabilityOnline += row.onlineCount;
                    availabilityTotal += row.totalCount;
                }
            }
            J onlineHistory = J::array();
            for (const auto& [sampledAt, bucket] : onlineBuckets)
                onlineHistory.push_back(J{{"sampled_at", sampledAt},
                    {"online_count", bucket.onlineCount}, {"total_count", bucket.totalCount}});
            const double availabilityRate = availabilityTotal > 0
                ? static_cast<double>(availabilityOnline) * 100.0 / static_cast<double>(availabilityTotal)
                : (adapterTotal > 0 ? static_cast<double>(adapterOnline) * 100.0 / adapterTotal : 0.0);

            jsonReply(ok(J{
                {"summary", J{{"total_commands", totalCommands}, {"total_rolls", totalRolls},
                    {"total_players", rankedUsers.size()}, {"active_groups", groupAggregates.size()},
                    {"adapter_online", adapterOnline}, {"adapter_total", adapterTotal},
                    {"availability_rate", availabilityRate},
                    {"uptime_seconds", static_cast<long long>(std::time(nullptr) - utils::getStartupEpoch())}}},
                {"filters", J{{"days", days}, {"platform", platformFilter}, {"adapter", adapterFilter},
                    {"platforms", platformOptions}, {"adapters", adapterOptions},
                    {"granularity", onlineGranularity}}},
                {"daily_usage", dailyUsage},
                {"usage_by_hour", hours},
                {"dice_faces", diceFaces},
                {"check_results", checkResults},
                {"command_distribution", commandDistribution},
                {"scope_comparison", scopeComparison},
                {"top_groups", topGroups},
                {"top_users", topUsers},
                {"adapter_availability", availability},
                {"online_history", onlineHistory},
                {"scoped_data_available", scopedCollectionStarted},
            }), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});
    // ── Players (auto-built profiles) ─────────────────────────
    // GET /api/players — list profiles (信任等级/QQ/昵称/上次指令/总指令数).
    app.registerHandler("/api/players", [st, &db](Req, CB&& cb) {
        try {
            // Only surface players who have actually issued ≥1 command. Profiles
            // are auto-created for everyone who talks (so we cache nickname/etc.),
            // but lurkers with 0 commands are hidden from the management UI.
            auto rows = st->get_all<PlayerProfileRow>(
                orm::order_by(&PlayerProfileRow::lastCmdAt).desc());
            std::map<std::string, PlayerProfileRow> merged;
            for (auto& r : rows) {
                if (r.cmdCount == 0 && r.favor == 0 && r.trustLevel == 0 && r.nickname.empty()) continue;  // skip empty placeholders
                auto it = merged.find(r.userId);
                if (it == merged.end()) merged.emplace(r.userId, r);
                else {
                    it->second.cmdCount += r.cmdCount;
                    it->second.groupCmdCount += r.groupCmdCount;
                    it->second.favor += r.favor;
                    it->second.trustLevel = (std::max)(it->second.trustLevel, r.trustLevel);
                    if (it->second.nickname.empty() && !r.nickname.empty()) it->second.nickname = r.nickname;
                }
            }
            J arr = J::array();
            QQOfficialNameCache officialProfiles;
            officialProfiles.attach(db);
            for (auto& [uid, r] : merged) {
                J bindings = J::array(); bool virtualId = identity::BindingStore::isVirtual(uid);
                try {
                    auto ids = st->get_all<IdentityRow>(orm::where(
                        orm::c(&IdentityRow::kind) == "user" and orm::c(&IdentityRow::publicId) == uid), orm::limit(1));
                    if (!ids.empty()) for (const auto& ep : st->get_all<IdentityEndpointRow>(orm::where(
                        orm::c(&IdentityEndpointRow::identityId) == ids.front().id)))
                        bindings.push_back(J{{"adapterType", ep.adapterType}, {"adapterAccount", ep.adapterAccount}, {"endpointId", ep.endpointId}});
                } catch (...) {}
                std::string avatarUrl;
                for (const auto& binding : bindings) {
                    if (binding.value("adapterType", "") != "qq_official") continue;
                    avatarUrl = officialProfiles.avatar(binding.value("adapterAccount", ""), binding.value("endpointId", ""));
                    if (!avatarUrl.empty()) break;
                }
                arr.push_back(J{
                    {"platform", r.platform}, {"userId", r.userId},
                    {"avatarUrl", avatarUrl},
                    {"nickname", r.nickname}, {"trustLevel", r.trustLevel},
                    {"cmdCount", r.cmdCount}, {"groupCmdCount", r.groupCmdCount},
                    {"favor", r.favor}, {"lastCmdAt", r.lastCmdAt},
                    {"createdAt", r.createdAt}, {"virtualId", virtualId}, {"bindings", bindings}
                });
            }
            jsonReply(ok(arr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // PUT /api/players/{platform}/{userId}  {trustLevel}  — edit trust.
    // DELETE /api/players/{platform}/{userId}             — remove profile.
    app.registerHandler("/api/players/{1}/{2}",
        [st, &cmdRouter](Req req, CB&& cb, const std::string& plat, const std::string& uid) {
        try {
            auto rows = st->get_all<PlayerProfileRow>(
                orm::where(orm::c(&PlayerProfileRow::platform) == plat
                    and orm::c(&PlayerProfileRow::userId) == uid));
            if (rows.empty()) { jsonReply(fail("not found"), std::move(cb)); return; }
            // 第三方登录的管理员（受限权限）只能处理信任等级低于自己的用户，也不能把人提到与自己同级或更高。
            std::string role;
            try { role = req->attributes()->get<std::string>("dn_role"); } catch (...) {}
            if (role == "admin") {
                int own = 0;
                try { own = req->attributes()->get<int>("dn_trust"); } catch (...) {}
                const int target = cmdRouter.isMasterUser(plat, uid) ? 256 : rows.front().trustLevel;
                bool allowed = target < own;
                if (allowed && req->method() != drogon::Delete) {
                    const auto body = J::parse(req->body(), nullptr, false);
                    if (body.is_object() && body.contains("trustLevel") && body.value("trustLevel", 0) >= own) allowed = false;
                }
                if (!allowed) { jsonReply(fail("无权修改信任等级不低于自己的用户"), std::move(cb)); return; }
            }
            if (req->method() == drogon::Delete) {
                st->remove_all<PlayerProfileRow>(
                    orm::where(orm::c(&PlayerProfileRow::platform) == plat
                        and orm::c(&PlayerProfileRow::userId) == uid));
                jsonReply(ok(), std::move(cb)); return;
            }
            auto j = J::parse(req->body());
            auto r = rows.front();
            if (j.contains("trustLevel")) r.trustLevel = j.value("trustLevel", 0);
            if (j.contains("favor")) r.favor = j.value("favor", 0);
            st->update(r);
            jsonReply(ok(), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put, drogon::Delete});

    // ── 各平台好友 uid 列表与删除能力。QQ 官方没有删除好友接口；其已
    // 绑定真实 QQ 的身份仅在 OneBot 好友列表确认后才可从 WebUI 删除。
    app.registerHandler("/api/friends", [&adapterMgr](Req, CB&& cb) {
        try {
            J lists = J::object(), deletePlatforms = J::array(), officialRealFriends = J::array();
            std::set<std::string> oneBotFriends;
            for (auto& a : adapterMgr.allAdapters()) {
                if (!a->isConnected()) continue;
                J arr = J::array();
                const auto friends = a->getFriendList();
                for (auto& f : friends) arr.push_back(f);
                // 同平台多适配器：合并
                if (lists.contains(a->platform()))
                    for (auto& v : arr) lists[a->platform()].push_back(v);
                else lists[a->platform()] = arr;
                const auto cap = a->capabilities();
                if (cap.value("friend_delete", false)) deletePlatforms.push_back(a->platform());
                if (a->platform() == "onebot_v11" || a->platform() == "milky")
                    oneBotFriends.insert(friends.begin(), friends.end());
            }
            for (const auto& id : oneBotFriends) officialRealFriends.push_back(id);
            jsonReply(ok(J{{"lists", lists}, {"deletePlatforms", deletePlatforms},
                             {"officialRealFriends", officialRealFriends}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // ── 玩家详情：该用户的全部资料（所在群/人物卡/设置键值/Lua插件数据）──
    app.registerHandler("/api/players/{1}/{2}/detail",
        [&db, &adapterMgr, &luaMod, st](Req, CB&& cb, const std::string& plat, const std::string& uid) {
        try {
            J out = J::object();
            // 所在群：chat.db 里该用户发过言的群（持久） + user_settings 出现过的群。
            // 私聊记录使用 private:<uid> 作为内部会话范围，不应显示为一个群。
            std::set<std::string> gids;
            const std::string privateScope = "private:" + uid;
            int64_t lastMessageAt = 0;
            if (auto* cst = db.getChatStorage()) {
                try {
                    auto v = cst->select(orm::distinct(&ChatMsgRow::groupId),
                        orm::where(orm::c(&ChatMsgRow::platform) == plat
                            and orm::c(&ChatMsgRow::userId) == uid));
                    for (auto& g : v) if (!g.empty() && g != privateScope) gids.insert(g);
                    auto messages = cst->get_all<ChatMsgRow>(
                        orm::where(orm::c(&ChatMsgRow::platform) == plat
                            and orm::c(&ChatMsgRow::userId) == uid),
                        orm::order_by(&ChatMsgRow::time).desc(), orm::limit(1));
                    if (!messages.empty()) lastMessageAt = messages.front().time;
                } catch (...) {}
            }
            out["lastMessageAt"] = lastMessageAt;
            auto settings = st->get_all<UserSettingRow>(
                orm::where(orm::c(&UserSettingRow::userId) == uid));
            for (auto& s : settings) if (!s.groupId.empty()) gids.insert(s.groupId);
            // 群名：经该平台已连接适配器的群缓存解析（查不到则回退群号）。
            std::shared_ptr<IAdapter> ad;
            for (auto& a : adapterMgr.allAdapters())
                if (a->platform() == plat && a->isConnected()) { ad = a; break; }
            J groups = J::array();
            for (auto& g : gids)
                groups.push_back(J{{"id", g}, {"name", ad ? ad->getGroupName(g) : g}});
            out["groups"] = groups;
            // 人物卡（cards.db，含各群绑定）。
            J cards = J::array();
            if (auto* crd = db.getCardStorage()) {
                try {
                    for (auto& r : crd->get_all<CharacterCardRow>(
                            orm::where(orm::c(&CharacterCardRow::userId) == uid))) {
                        J attrs = J::parse(r.attrs, nullptr, false);
                        if (!attrs.is_object()) attrs = J::object();
                        J bound = J::array();
                        for (auto& s : settings)
                            if (s.key == "cardBind" && s.value == r.name) bound.push_back(s.groupId);
                        cards.push_back(J{{"id", r.id}, {"name", r.name},
                                          {"attrs", attrs}, {"bound", bound},
                                          {"updatedAt", r.updatedAt}});
                    }
                } catch (...) {}
            }
            out["cards"] = cards;
            // 设置键值（.nn/.set/上限/武器/牌堆背包… user_settings 全量，按行可改删）。
            J sarr = J::array();
            for (auto& s : settings)
                sarr.push_back(J{{"id", s.id}, {"groupId", s.groupId}, {"key", s.key}, {"value", s.value}});
            out["settings"] = sarr;
            // Lua 插件变量（lua_conf u:<uid>）与 Lua 卡片数据（lua_card，如背包）。
            J lv = J::array();
            for (auto& [k, v] : luaMod.confAllOf("u:" + uid))
                lv.push_back(J{{"key", k}, {"value", v}});
            out["luaVars"] = lv;
            J lc = J::array();
            for (auto& [sc, d] : luaMod.cardAllOf(uid))
                lc.push_back(J{{"scope", sc}, {"data", d}});
            out["luaCards"] = lc;
            jsonReply(ok(out), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // 人物卡属性改/删：{card, attr, value?}（value 缺省/null → 删除该属性）。
    app.registerHandler("/api/players/{1}/{2}/card-attr",
        [&db](Req req, CB&& cb, const std::string&, const std::string& uid) {
        try {
            auto j = J::parse(req->body());
            std::string card = j.value("card", std::string());
            std::string attr = j.value("attr", std::string());
            if (attr.empty()) { jsonReply(fail("attr required"), std::move(cb)); return; }
            auto* crd = db.getCardStorage();
            if (!crd) { jsonReply(fail("cards.db unavailable"), std::move(cb)); return; }
            auto rows = crd->get_all<CharacterCardRow>(
                orm::where(orm::c(&CharacterCardRow::userId) == uid
                    and orm::c(&CharacterCardRow::name) == card));
            if (rows.empty()) { jsonReply(fail("card not found"), std::move(cb)); return; }
            auto r = rows.front();
            J attrs = J::parse(r.attrs, nullptr, false);
            if (!attrs.is_object()) attrs = J::object();
            if (!j.contains("value") || j["value"].is_null()) attrs.erase(attr);
            else attrs[attr] = j["value"];   // 前端按内容传 number 或 string，原样保存
            r.attrs = attrs.dump();
            crd->update(r);
            jsonReply(ok(), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 删除整张人物卡（连带清掉指向它的各群绑定）：{card}。
    app.registerHandler("/api/players/{1}/{2}/card-del",
        [&db, st](Req req, CB&& cb, const std::string&, const std::string& uid) {
        try {
            auto j = J::parse(req->body());
            std::string card = j.value("card", std::string());
            auto* crd = db.getCardStorage();
            if (!crd) { jsonReply(fail("cards.db unavailable"), std::move(cb)); return; }
            crd->remove_all<CharacterCardRow>(
                orm::where(orm::c(&CharacterCardRow::userId) == uid
                    and orm::c(&CharacterCardRow::name) == card));
            st->remove_all<UserSettingRow>(
                orm::where(orm::c(&UserSettingRow::userId) == uid
                    and orm::c(&UserSettingRow::key) == std::string("cardBind")
                    and orm::c(&UserSettingRow::value) == card));
            jsonReply(ok(), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 设置键值改/删：{id, value?}（value 缺省/null → 删除该行）。
    app.registerHandler("/api/players/{1}/{2}/setting",
        [st](Req req, CB&& cb, const std::string&, const std::string& uid) {
        try {
            auto j = J::parse(req->body());
            int id = j.value("id", 0);
            UserSettingRow row;
            try { row = st->get<UserSettingRow>(id); }
            catch (...) { jsonReply(fail("setting not found"), std::move(cb)); return; }
            if (row.userId != uid) { jsonReply(fail("user mismatch"), std::move(cb)); return; }
            if (!j.contains("value") || j["value"].is_null()) st->remove<UserSettingRow>(id);
            else { row.value = j["value"].is_string() ? j["value"].get<std::string>() : j["value"].dump(); st->update(row); }
            jsonReply(ok(), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Lua 插件变量改/删：{key, value?}（value 缺省/null/空串 → 删除）。
    app.registerHandler("/api/players/{1}/{2}/luavar",
        [&luaMod](Req req, CB&& cb, const std::string&, const std::string& uid) {
        try {
            auto j = J::parse(req->body());
            std::string key = j.value("key", std::string());
            if (key.empty()) { jsonReply(fail("key required"), std::move(cb)); return; }
            std::string val;
            if (j.contains("value") && !j["value"].is_null())
                val = j["value"].is_string() ? j["value"].get<std::string>() : j["value"].dump();
            luaMod.confSet("u:" + uid, key, val);   // 空串即删除（confSet 语义）
            jsonReply(ok(), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Lua 卡片数据改/删：{scope, data?}（data 缺省/null → 删除；否则须为 JSON 对象串）。
    app.registerHandler("/api/players/{1}/{2}/luacard",
        [&luaMod](Req req, CB&& cb, const std::string&, const std::string& uid) {
        try {
            auto j = J::parse(req->body());
            std::string scope = j.value("scope", std::string());
            if (!j.contains("data") || j["data"].is_null()) { luaMod.cardDel(uid, scope); jsonReply(ok(), std::move(cb)); return; }
            std::string data = j["data"].is_string() ? j["data"].get<std::string>() : j["data"].dump();
            J parsed = J::parse(data, nullptr, false);
            if (!parsed.is_object()) { jsonReply(fail("data must be a JSON object"), std::move(cb)); return; }
            luaMod.cardSave(uid, scope, parsed.dump());
            jsonReply(ok(), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Pick a connected adapter for a platform.  A binding carries its adapter
    // account too, so a simulation can deliberately choose between multiple
    // official bots instead of accidentally using the first one.
    static auto pickAdapter = [](AdapterManager& mgr, const std::string& plat,
                                 const std::string& account = {}) -> AdapterPtr {
        AdapterPtr any;
        for (auto& a : mgr.allAdapters()) {
            if (!a->isConnected()) continue;
            if (a->platform() == plat) {
                if (!any) any = a;
                if (account.empty() || a->id() == account) return a;
                if (plat == "qq_official") {
                    auto official = std::dynamic_pointer_cast<QQOfficialAdapter>(a);
                    if (official && official->appId() == account) return a;
                }
            }
        }
        return account.empty() ? any : nullptr;
    };

    // WebUI stores and displays conversations under a public identity, while
    // adapters must send to their own native endpoint.  Resolve the selected
    // binding exactly so a virtual public number is never sent to a platform
    // API as though it were a real group/user id.
    static auto selectedTransportEndpoint = [](Database& database, const std::string& publicId,
                                               const std::string& type, const std::string& account,
                                               const std::string& requestedEndpoint,
                                               identity::Kind kind) -> std::string {
        const auto endpoints = identity::BindingStore::instance().endpoints(database, publicId, kind);
        if (endpoints.empty()) {
            return identity::BindingStore::isVirtual(publicId) ? std::string{} : publicId;
        }
        for (const auto& endpoint : endpoints) {
            if (endpoint.adapterType != type) continue;
            if (!account.empty() && endpoint.adapterAccount != account) continue;
            if (!requestedEndpoint.empty() && endpoint.endpointId != requestedEndpoint) continue;
            return endpoint.endpointId;
        }
        return {};
    };

    // Read an id field that may be a number or string (OneBot inconsistency).
    static auto idStr = [](const J& m, const char* key) -> std::string {
        if (!m.contains(key) || m[key].is_null()) return "";
        const auto& v = m[key];
        if (v.is_string()) return v.get<std::string>();
        if (v.is_number()) return std::to_string(v.get<int64_t>());
        return "";
    };

    // GET /api/groups — live joined-group list merged with group_settings.
    app.registerHandler("/api/groups", [st, &adapterMgr, &cfg, &db](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Post) {
                auto j = J::parse(req->body());
                std::string plat = j.value("platform", "onebot_v11");
                std::string gid  = j.value("groupId", "");
                if (gid.empty()) { jsonReply(fail("groupId required"), std::move(cb)); return; }
                group_management::restoreRecord(*st, j.value("adapterId", std::string()), plat, gid);
                if (gsGet(st, plat, gid, "enabled").empty()) gsSet(st, plat, gid, "enabled", "1");
                jsonReply(ok(J{{"platform",plat},{"groupId",gid}}), std::move(cb));
                return;
            }
            group_management::discoverRecords(db, adapterMgr);
            jsonReply(ok(group_management::listRecords(db, adapterMgr, cfg)), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});

    // PUT/DELETE /api/groups/{platform}/{groupId}
    app.registerHandler("/api/groups/{1}/{2}",
        [st, &adapterMgr, &cfg, &cmdRouter](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            J j = J::object();
            if (!req->body().empty()) j = J::parse(req->body());
            const std::string adapterId = j.value("adapterId", std::string());
            const std::string endpointId = j.value("endpointId", gid);
            if (req->method() == drogon::Delete) {
                if (j.contains("onlyIfLeft") && !j["onlyIfLeft"].is_boolean())
                    throw std::invalid_argument("onlyIfLeft must be boolean");
                group_management::removeRecord(*st, adapterId, plat, gid,
                    j.value("endpointId", std::string()), j.value("onlyIfLeft", false));
                jsonReply(ok(nullptr), std::move(cb));
                return;
            }
            auto a = !adapterId.empty() ? adapterMgr.getAdapter(adapterId) : pickAdapter(adapterMgr, plat);
            auto setAccount = [&](const std::string& key, const std::string& value) {
                if (!adapterId.empty()) agsSet(st, adapterId, plat, gid, endpointId, key, value);
                else gsSet(st, plat, gid, key, value);
            };
            Message control;
            control.type = MessageType::kGroup; control.platform = plat;
            control.targetId = gid; control.adapterId = adapterId;
            control.extra = {{"__identity_native_target", endpointId}};
            // Validate all switches before writing any of them.
            for (const auto* field : {"enabled", "log_enabled", "reply_enabled", "roll_enabled", "plugin_enabled", "ai_enabled", "locked"})
                if (j.contains(field) && !j[field].is_boolean()) throw std::invalid_argument(std::string(field) + " must be boolean");
            const bool wasRecording = cmdRouter.isLogRecording(control);
            if (j.contains("enabled")) cmdRouter.updateGroupControl(Locale::kZhHans, control, "", j["enabled"].get<bool>());
            for (const auto* feature : {"log", "reply", "roll", "plugin"}) {
                const std::string field = std::string(feature) + "_enabled";
                if (j.contains(field)) cmdRouter.updateGroupControl(Locale::kZhHans, control, feature, j[field].get<bool>());
            }
            J controlResult = {{"logPaused", wasRecording && !cmdRouter.isLogRecording(control)},
                {"logName", cmdRouter.getGroupSettingFor(plat, gid, "activeLogName", adapterId)}};
            if (j.contains("ai_enabled")) setAccount("aiEnabled", j["ai_enabled"].get<bool>() ? "1" : "0");
            if (j.contains("locked")) setAccount("locked", j["locked"].get<bool>() ? "1" : "0");
            if (j.contains("remark"))  gsSet(st, plat, gid, "remark", j["remark"].get<std::string>());
            if (j.contains("card")) {
                std::string card = j["card"].get<std::string>();
                setAccount("card", card);
                if (a) a->setGroupCard(endpointId, a->getLoginId(), card);
            }
            if (j.contains("name") && a) a->setGroupName(endpointId, j["name"].get<std::string>());
            if (j.contains("welcome")) setAccount("welcome", j["welcome"].get<std::string>());
            if (j.contains("welcome_delay")) {
                std::string sv = j["welcome_delay"].get<std::string>();
                if (sv.empty()) { setAccount("welcome_delay", ""); }
                else { int val = std::stoi(sv); int mn = cfg.get<int>("events/welcome_min_delay", 0); if (val > 0 && val < mn) val = mn; setAccount("welcome_delay", std::to_string(val)); }
            }
            if (j.contains("welcome_cooldown")) {
                std::string sv = j["welcome_cooldown"].get<std::string>();
                if (sv.empty()) { setAccount("welcome_cooldown", ""); }
                else { int val = std::stoi(sv); int mn = cfg.get<int>("events/welcome_min_cooldown", 0); if (val > 0 && val < mn) val = mn; setAccount("welcome_cooldown", std::to_string(val)); }
            }
            // 网页端设置本群回复语言（写 locale_settings，Resolver 直读 DB 即时生效；空串=清除覆盖）。
            if (j.contains("locale")) {
                std::string lc = j["locale"].get<std::string>();
                if (!adapterId.empty()) { setAccount("locale", lc); }
                std::string key = plat + ":" + gid;
                if (!adapterId.empty()) { jsonReply(ok(controlResult), std::move(cb)); return; }
                st->remove_all<LocaleSettingRow>(
                    orm::where(orm::c(&LocaleSettingRow::scope) == std::string("group")
                        and orm::c(&LocaleSettingRow::scopeKey) == key));
                if (!lc.empty()) {
                    LocaleSettingRow r; r.scope = "group"; r.scopeKey = key; r.locale = lc;
                    st->insert(r);
                }
            }
            jsonReply(ok(controlResult), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put, drogon::Delete});

    // POST /api/groups/{platform}/{groupId}/action  {action: leave|message, text?}
    app.registerHandler("/api/groups/{1}/{2}/action",
        [st, &adapterMgr, &cfg](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            auto j = J::parse(req->body());
            std::string action = j.value("action", "");
            std::string adapterId = j.value("adapterId", std::string());
            std::string endpointId = j.value("endpointId", gid);
            auto a = !adapterId.empty() ? adapterMgr.getAdapter(adapterId) : pickAdapter(adapterMgr, plat);
            if (!a) { jsonReply(fail("no connected adapter"), std::move(cb)); return; }
            if (action == "leave") {
                if (!a->isConnected()) throw std::invalid_argument("The selected bot account is offline");
                if (!a->supportsGroupLeave()) throw std::invalid_argument("This adapter does not support leaving groups");
                if (a->platform() != plat) throw std::invalid_argument("Adapter platform does not match the selected group");
                if (j.contains("removeRecord") && !j["removeRecord"].is_boolean())
                    throw std::invalid_argument("removeRecord must be boolean");
                group_management::requestLeave(*st, adapterId, plat, gid,
                    j.value("endpointId", std::string()), j.value("removeRecord", false),
                    [&](const std::string& endpoint) {
                        auto context = dice::notice::webContext(req, adapterMgr);
                        context.origin.platform = plat; context.origin.adapterId = a->id();
                        ProcessingScope scope(std::move(context));
                        dice::notice::LeaveIntent intent; intent.cause = "面板退群";
                        if (!dice::notice::requestGroupLeave(cfg, adapterMgr, a, endpoint, std::move(intent)))
                            throw std::runtime_error("退群请求未提交，请检查适配器状态和通知中的原因");
                    });
            }
            else if (action == "message") a->sendGroupMessage(endpointId, j.value("text", ""));
            else { jsonReply(fail("unknown action"), std::move(cb)); return; }
            jsonReply(ok(J{{"accepted", true}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // GET /api/groups/{platform}/{groupId}/members — member list + bot's role.
    app.registerHandler("/api/groups/{1}/{2}/members",
        [&adapterMgr](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            std::string adapterId = req->getParameter("adapterId");
            std::string endpointId = req->getParameter("endpointId");
            if (endpointId.empty()) endpointId = gid;
            auto a = !adapterId.empty() ? adapterMgr.getAdapter(adapterId) : pickAdapter(adapterMgr, plat);
            if (!a) { jsonReply(fail("no connected adapter"), std::move(cb)); return; }
            a->refreshMembers(endpointId);
            J members = a->getMembers(endpointId), out = J::array();
            for (auto& m : members) {
                std::string title = m.value("title", std::string());
                if (title.empty()) title = m.value("special_title", std::string());
                out.push_back(J{
                    {"userId", idStr(m, "user_id")},
                    {"nickname", m.value("nickname", std::string())},
                    {"card", m.value("card", std::string())},
                    {"role", m.value("role", std::string("member"))},
                    {"title", title}
                });
            }
            jsonReply(ok(J{{"botRole", a->getSelfRole(endpointId)}, {"members", out}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // ── 群文件 ──────────────────────────────────────────
    // GET /api/groups/{p}/{g}/files[?folder=<id>] — 根目录或某文件夹的文件/子文件夹。
    // 经适配器同步调用 get_group_root_files / get_group_files_by_folder（NapCat/go-cqhttp）。
    app.registerHandler("/api/groups/{1}/{2}/files",
        [&adapterMgr](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            auto a = pickAdapter(adapterMgr, plat);
            if (!a) { jsonReply(fail("no connected adapter"), std::move(cb)); return; }
            std::string folder = req->getParameter("folder");
            long long gidNum = 0; try { gidNum = std::stoll(gid); } catch (...) {}
            J resp = folder.empty()
                ? a->invokeAction("get_group_root_files", J{{"group_id", gidNum}})
                : a->invokeAction("get_group_files_by_folder", J{{"group_id", gidNum}, {"folder_id", folder}});
            if (!resp.is_object() || !resp.contains("data") || !resp["data"].is_object()) {
                jsonReply(fail("group files unavailable (adapter timeout or unsupported)"), std::move(cb)); return;
            }
            const J& d = resp["data"];
            J files = J::array(), folders = J::array();
            if (d.contains("files") && d["files"].is_array())
                for (auto& f : d["files"]) {
                    if (!f.is_object()) continue;
                    files.push_back(J{
                        {"fileId", f.contains("file_id") ? (f["file_id"].is_string() ? f["file_id"].get<std::string>() : f["file_id"].dump()) : ""},
                        {"name", f.value("file_name", std::string())},
                        {"size", f.contains("file_size") ? (f["file_size"].is_number() ? f["file_size"].get<long long>() : 0) : 0},
                        {"busid", f.contains("busid") && f["busid"].is_number() ? f["busid"].get<long long>() : 0},
                        {"uploadTime", f.contains("upload_time") && f["upload_time"].is_number() ? f["upload_time"].get<long long>() : 0},
                        {"uploader", f.contains("uploader") ? (f["uploader"].is_string() ? f["uploader"].get<std::string>() : (f["uploader"].is_number() ? std::to_string(f["uploader"].get<long long>()) : "")) : ""},
                        {"uploaderName", f.value("uploader_name", std::string())},
                        {"downloadTimes", f.contains("download_times") && f["download_times"].is_number() ? f["download_times"].get<long long>() : 0}
                    });
                }
            if (d.contains("folders") && d["folders"].is_array())
                for (auto& f : d["folders"]) {
                    if (!f.is_object()) continue;
                    folders.push_back(J{
                        {"folderId", f.contains("folder_id") ? (f["folder_id"].is_string() ? f["folder_id"].get<std::string>() : f["folder_id"].dump()) : ""},
                        {"name", f.value("folder_name", std::string())},
                        {"count", f.contains("total_file_count") && f["total_file_count"].is_number() ? f["total_file_count"].get<long long>() : 0}
                    });
                }
            jsonReply(ok(J{{"files", files}, {"folders", folders}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // 取群文件直链（get_group_file_url）。@return 空=不可用。
    auto groupFileUrl = [&adapterMgr](const std::string& plat, const std::string& gid,
                                      const std::string& fileId, const std::string& busid) -> std::string {
        auto a = pickAdapter(adapterMgr, plat);
        if (!a || fileId.empty()) return "";
        long long gidNum = 0; try { gidNum = std::stoll(gid); } catch (...) {}
        J p{{"group_id", gidNum}, {"file_id", fileId}};
        if (!busid.empty()) { try { p["busid"] = std::stoll(busid); } catch (...) {} }
        J resp = a->invokeAction("get_group_file_url", p);
        if (resp.is_object() && resp.contains("data") && resp["data"].is_object())
            return resp["data"].value("url", std::string());
        return "";
    };

    // GET /api/groups/{p}/{g}/file-url?file_id=..&busid=.. — 文件下载直链。
    app.registerHandler("/api/groups/{1}/{2}/file-url",
        [groupFileUrl](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            std::string url = groupFileUrl(plat, gid, req->getParameter("file_id"), req->getParameter("busid"));
            if (url.empty()) { jsonReply(fail("file url unavailable"), std::move(cb)); return; }
            jsonReply(ok(J{{"url", url}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // GET /api/groups/{p}/{g}/file-download?file_id=..&busid=..&name=.. — 下载代理。
    // 直链的路径是 file_id（下载得到乱码文件名），经本端中转后用 Content-Disposition
    // 还原真实文件名。文件先 curl 到临时目录再作为附件回给浏览器（残留 1 小时后清理）。
    app.registerHandler("/api/groups/{1}/{2}/file-download",
        [groupFileUrl](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            std::string url = groupFileUrl(plat, gid, req->getParameter("file_id"), req->getParameter("busid"));
            if (url.empty()) { jsonReply(fail("file url unavailable"), std::move(cb)); return; }
            namespace fs = std::filesystem;
            fs::create_directories("data/tmp");
            try {   // 清理 1 小时前的残留临时件
                auto now = fs::file_time_type::clock::now();
                for (auto& e : fs::directory_iterator("data/tmp")) {
                    if (!e.is_regular_file()) continue;
                    if (now - e.last_write_time() > std::chrono::hours(1)) { std::error_code ec; fs::remove(e.path(), ec); }
                }
            } catch (...) {}
            static std::atomic<long> s_dlSeq{0};
            std::string tmp = "data/tmp/gf_" + std::to_string((long long)std::time(nullptr))
                            + "_" + std::to_string(++s_dlSeq) + ".bin";
            {
                dice::http::Fetch req;
                req.url = url;
                req.output = tmp;
                req.timeoutSec = 300;
                req.allowHttp = true;
                const auto result = dice::http::fetch(req);
                std::error_code ec;
                if (!result.ok()) {
                    fs::remove(tmp, ec);
                    std::string detail = "group file download failed: " +
                        (result.error.empty() ? ("HTTP " + std::to_string(result.http)) : result.error);
                    if (result.curlCode == 60) detail += " (TLS certificate validation failed; verify the download hostname)";
                    auto response = drogon::HttpResponse::newHttpResponse();
                    response->setContentTypeCode(drogon::CT_APPLICATION_JSON);
                    response->setBody(fail(detail).dump());
                    response->setStatusCode(drogon::k502BadGateway);
                    cb(response); return;
                }
            }
            std::error_code ec;
            if (!fs::is_regular_file(tmp, ec)) {
                jsonReply(fail("download did not create a file"), std::move(cb)); return;
            }
            std::string name = req->getParameter("name");
            if (name.empty()) name = "groupfile.bin";
            // Content-Disposition：ASCII 回退 + RFC 5987 filename*（UTF-8 百分号编码）。
            auto pct = [](const std::string& s) {
                static const char* hex = "0123456789ABCDEF"; std::string o;
                for (unsigned char c : s) {
                    if (std::isalnum(c) || c == '.' || c == '-' || c == '_') o += (char)c;
                    else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
                }
                return o;
            };
            std::string ascii;
            for (char c : name) ascii += ((unsigned char)c >= 0x20 && (unsigned char)c < 0x80 && c != '"' && c != '\\') ? c : '_';
            auto fileResp = drogon::HttpResponse::newFileResponse(tmp);
            fileResp->setContentTypeString("application/octet-stream");
            fileResp->addHeader("Content-Disposition",
                "attachment; filename=\"" + ascii + "\"; filename*=UTF-8''" + pct(name));
            cb(fileResp);
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get});

    // POST /api/groups/{p}/{g}/file-upload — 网页上传文件到群文件。
    // Body: { name, content(dataURL 或裸 base64) }。经适配器 upload_group_file
    //（本地路径优先，失败自动回退 base64://，见 onebot_v11_adapter）。
    app.registerHandler("/api/groups/{1}/{2}/file-upload",
        [&adapterMgr](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            auto j = J::parse(req->body());
            std::string name = j.value("name", std::string());
            std::string content = j.value("content", std::string());
            if (name.empty() || content.empty()) { jsonReply(fail("name/content required"), std::move(cb)); return; }
            // 防路径穿越：只留 basename
            if (auto p = name.find_last_of("/\\"); p != std::string::npos) name = name.substr(p + 1);
            // dataURL 前缀剥离
            if (auto comma = content.find(";base64,"); comma != std::string::npos) content = content.substr(comma + 8);
            else if (auto c2 = content.find(','); c2 != std::string::npos && content.rfind("data:", 0) == 0) content = content.substr(c2 + 1);
            std::string bytes = drogon::utils::base64Decode(content);
            if (bytes.empty()) { jsonReply(fail("empty/invalid file"), std::move(cb)); return; }
            if (bytes.size() > 30 * 1024 * 1024) { jsonReply(fail("file too large (>30MB)"), std::move(cb)); return; }
            auto a = pickAdapter(adapterMgr, plat);
            if (!a) { jsonReply(fail("no connected adapter"), std::move(cb)); return; }
            a->uploadGroupFile(gid, name, bytes);
            jsonReply(ok(J{{"queued", true}, {"name", name}, {"size", bytes.size()}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // POST /api/groups/{platform}/{groupId}/member-action  {action,userId,...}
    app.registerHandler("/api/groups/{1}/{2}/member-action",
        [&adapterMgr, &i18n](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            auto j = J::parse(req->body());
            std::string adapterId = j.value("adapterId", std::string());
            std::string endpointId = j.value("endpointId", gid);
            auto a = !adapterId.empty() ? adapterMgr.getAdapter(adapterId) : pickAdapter(adapterMgr, plat);
            if (!a) { jsonReply(fail("no connected adapter"), std::move(cb)); return; }
            std::string action = j.value("action", ""), uid = j.value("userId", "");
            if (uid.empty()) { jsonReply(fail("userId required"), std::move(cb)); return; }
            // 自身权限不足（原版 strSelfPermissionErr）：骰子非管理员时拒绝管理类操作。
            if (action == "ban" || action == "unban" || action == "kick" ||
                action == "card" || action == "title") {
                std::string selfRole = a->getSelfRole(endpointId);
                if (selfRole == "member") {
                    jsonReply(fail(i18n.tr(localeFromString("zh-Hans"), "gate.self_perm")), std::move(cb));
                    return;
                }
            }
            if (action == "ban")        a->setGroupBan(endpointId, uid, j.value("duration", 600));
            else if (action == "unban") a->setGroupBan(endpointId, uid, 0);
            else if (action == "kick")  a->setGroupKick(endpointId, uid);
            else if (action == "card")  a->setGroupCard(endpointId, uid, j.value("card", std::string()));
            else if (action == "title") a->setGroupSpecialTitle(endpointId, uid, j.value("title", std::string()));
            else { jsonReply(fail("unknown action"), std::move(cb)); return; }
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Authenticated, account-scoped access to the documented QQ action set.
    // No arbitrary URL/method proxy and no token is returned to clients.
    app.registerHandler("/api/adapters/{1}/qq-official-actions",
        [&adapterMgr](Req req, CB&& cb, const std::string& adapterId) {
        try {
            auto adapter = adapterMgr.getAdapter(adapterId);
            if (!adapter || adapter->platform() != "qq_official") { jsonReply(fail("QQ Official adapter required"), std::move(cb)); return; }
            const auto caps = adapter->capabilities();
            const auto actions = caps.value("api_actions", J::array());
            if (req->method() == drogon::Get) { jsonReply(ok(J{{"actions", actions}, {"capabilities", caps}}), std::move(cb)); return; }
            const auto posted = J::parse(req->body(), nullptr, false);
            if (!posted.is_object()) { jsonReply(fail("invalid JSON request"), std::move(cb)); return; }
            const auto action = posted.value("action", std::string());
            if (std::find(actions.begin(), actions.end(), J(action)) == actions.end()) { jsonReply(fail("unsupported QQ Official action"), std::move(cb)); return; }
            const auto params = posted.value("params", J::object());
            adapter->invokeActionAsync(action, params, [cb = std::move(cb)](J result) mutable {
                if (!result.is_object() || !result.value("ok", false)) {
                    jsonReply(fail(result.is_object() ? result.value("message", std::string("QQ Official action failed")) : "QQ Official action returned no result"), std::move(cb)); return;
                }
                jsonReply(ok(result.value("data", J::object())), std::move(cb));
            });
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});

    // QQ 官方机器人 2.0 群管理：禁言、用户入群审批与自动审批策略。
    // OpenID 是适配器账号级标识，必须使用当前群详情所选账号的 endpointId。
    app.registerHandler("/api/groups/{1}/{2}/qq-official-admin",
        [&adapterMgr, &db](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            const J posted = req->method() == drogon::Get ? J::object() : J::parse(req->body(), nullptr, false);
            if (req->method() != drogon::Get && !posted.is_object()) {
                jsonReply(fail("invalid JSON request"), std::move(cb)); return;
            }
            const std::string adapterId = req->method() == drogon::Get
                ? req->getParameter("adapterId") : posted.value("adapterId", std::string());
            auto a = !adapterId.empty() ? adapterMgr.getAdapter(adapterId) : pickAdapter(adapterMgr, plat);
            if (!a || a->platform() != "qq_official") {
                jsonReply(fail("QQ Official adapter required"), std::move(cb)); return;
            }
            const std::string endpointId = req->method() == drogon::Get
                ? req->getParameter("endpointId") : posted.value("endpointId", std::string());
            auto official = std::dynamic_pointer_cast<QQOfficialAdapter>(a);
            const auto target = official ? selectedTransportEndpoint(db, gid, "qq_official", official->appId(),
                endpointId == gid ? std::string() : endpointId, identity::Kind::Group) : std::string();
            if (target.empty()) { jsonReply(fail("selected adapter is not bound to this group"), std::move(cb)); return; }
            J params = posted;
            params["groupId"] = target;
            std::string action;
            if (req->method() == drogon::Get) {
                const std::string section = req->getParameter("section");
                if (section == "mute") action = "qq_get_mute";
                else if (section == "requests") action = "qq_join_requests";
                else if (section == "strategies") action = "qq_list_join_strategies";
                else if (section == "info") action = "qq_group_info";
                else if (section == "botState") action = "qq_bot_state";
                else if (section == "announces") action = "qq_group_announces";
                else if (section == "recallCheck") {
                    action = "qq_check_recall";
                    params["messageId"] = req->getParameter("messageId");
                }
                else if (section == "members") action = "qq_group_members";
                else if (section == "blacklist") action = "qq_blacklist";
                else { jsonReply(fail("unknown section"), std::move(cb)); return; }
                const std::string cursor = req->getParameter("cursor");
                if (!cursor.empty()) params["cursor"] = cursor;
                const std::string limit = req->getParameter("limit");
                if (!limit.empty()) { try { params["limit"] = (std::min)(section == "announces" || section == "requests" ? 50 : 100, (std::max)(1, std::stoi(limit))); } catch (...) {} }
            } else {
                const std::string op = posted.value("action", std::string());
                if (op == "setMute") action = "qq_set_mute";
                else if (op == "approveJoin") action = "qq_approve_join";
                else if (op == "createStrategy") action = "qq_create_join_strategy";
                else if (op == "updateStrategy") action = "qq_update_join_strategy";
                else if (op == "deleteStrategy") action = "qq_delete_join_strategy";
                else if (op == "executeStrategy") action = "qq_execute_join_strategy";
                else if (op == "updateWhitelist") action = "qq_update_join_whitelist";
                else if (op == "setBlacklist") action = "qq_set_blacklist";
                else if (op == "removeMembers") action = "qq_remove_members";
                else if (op == "recall") action = "qq_recall";
                else if (op == "recallMember") action = "qq_recall_member";
                else { jsonReply(fail("unknown action"), std::move(cb)); return; }
            }
            const auto recalledId = action == "qq_recall" || action == "qq_recall_member"
                ? qqprotocol::text(params, "messageId") : std::string();
            a->invokeActionAsync(action, params, [action, &db, gid, account = a->id(), recalledId, cb = std::move(cb)](J result) mutable {
                if (!result.is_object()) { jsonReply(fail("QQ Official action returned no result"), std::move(cb)); return; }
                const auto recallCode = result.value("error_code", 0);
                if (!recalledId.empty() && (result.value("ok", false) || recallCode == 40064009 || recallCode == 40064010)) {
                    GroupChatLog::instance().markRecalled("qq_official:" + gid, recalledId, account);
                    if (auto* store = db.getChatStorage()) try {
                        store->update_all(orm::set(orm::c(&ChatMsgRow::recalled) = 1), orm::where(
                            orm::c(&ChatMsgRow::platform) == std::string("qq_official") and
                            orm::c(&ChatMsgRow::groupId) == gid and orm::c(&ChatMsgRow::adapterId) == account and
                            orm::c(&ChatMsgRow::msgId) == recalledId));
                    } catch (const std::exception& e) { DICE_LOG_WARN("群消息撤回状态保存失败: {}", e.what()); }
                }
                if (!result.value("ok", false)) {
                    const int code = result.value("error_code", 0);
                    jsonReply(fail(result.value("message", std::string("QQ Official action failed")), code > 0 ? code : 1), std::move(cb));
                    return;
                }
                auto data = result.value("data", J::object());
                if (action == "qq_group_announces") {
                    if (!data.contains("announces") || !data["announces"].is_array()) {
                        jsonReply(fail("Invalid QQ announcement response"), std::move(cb)); return;
                    }
                    // Return only documented public announcement fields to the panel.
                    J rows = J::array();
                    for (const auto& entry : data["announces"]) {
                        if (!entry.is_object()) continue;
                        J row = J::object();
                        for (auto field : {"type", "content", "publish_time", "pinned", "publisher_openid",
                                           "publisher_name", "read_count", "images"})
                            if (entry.contains(field)) row[field] = entry[field];
                        rows.push_back(std::move(row));
                    }
                    data = {{"announces", std::move(rows)}, {"next_cursor", qqprotocol::text(data, "next_cursor")}};
                } else if (action == "qq_group_info" && data.is_object()) {
                    for (auto key : {"owner_openid", "owner_union_openid"})
                        if (data.contains(key) && !data[key].is_string()) data.erase(key);
                }
                jsonReply(ok(data), std::move(cb));
            });
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});
    // One panel send, reported once, or twice when the platform is slow: first
    // pending, then the outcome.  recorded = the adapter writes the chat window
    // itself once the platform confirms (OneBot), so the route must not.
    struct PanelOutcome {
        std::string displayed, messageId, error;
        bool pending = false, unconfirmed = false, recorded = false;
    };
    auto sendPanelMessage = [](const AdapterPtr& adapter, const std::string& target,
                               MessageType type, const std::string& text,
                               const std::string& replyTo,
                               std::function<void(const PanelOutcome&)> complete) {
        if (!replyTo.empty() && !adapter->supportsMessageReply()) throw std::invalid_argument("adapter does not support message replies");
        if (replyTo.size() > 256 || replyTo.find_first_of("[]&, \t\r\n") != std::string::npos)
            throw std::invalid_argument("invalid reply message ID");
        Message original;
        original.type = type;
        original.id = replyTo;
        original.platform = adapter->platform();
        original.adapterId = adapter->id();
        original.selfId = adapter->getLoginId();
        original.targetId = target;
        original.extra = {{"__identity_native_target", target}, {"__panel_reply_to", replyTo}};
        auto displayed = replyTo.empty() ? text : "[CQ:reply,id=" + replyTo + "]" + text;
        if (auto onebot = std::dynamic_pointer_cast<OneBotV11Adapter>(adapter)) {
            const bool recorded = onebot->recordsOutgoing();
            onebot->sendPanelMessage(std::move(original), text,
                [complete = std::move(complete), displayed = std::move(displayed), recorded](
                        const OneBotV11Adapter::PanelSendResult& result) {
                    PanelOutcome outcome;
                    outcome.displayed = displayed;
                    outcome.messageId = result.messageId;
                    outcome.error = result.error;
                    outcome.pending = result.pending;
                    outcome.unconfirmed = result.unconfirmed;
                    outcome.recorded = recorded;
                    complete(outcome);
                });
            return;
        }
        if (auto official = std::dynamic_pointer_cast<QQOfficialAdapter>(adapter)) {
            if (official->sendPanelGroupText(original, text, [complete, displayed](J result) mutable {
                PanelOutcome outcome;
                if (!result.value("ok", false)) {
                    outcome.error = result.value("message", std::string("QQ Official send failed"));
                } else {
                    outcome.displayed = displayed;
                    outcome.messageId = qqprotocol::text(result["data"], "id");
                }
                complete(outcome);
            })) return;
        }
        if (!replyTo.empty()) adapter->sendReply(original, text);
        else if (type == MessageType::kGroup) adapter->sendGroupMessage(target, text);
        else adapter->sendPrivateMessage(target, text);
        PanelOutcome outcome;
        outcome.displayed = std::move(displayed);
        complete(outcome);
    };

    // Panel sends still awaiting confirmation when the route answered. The
    // panel asks GET /api/chat/outgoing/{ref} until there is an outcome.
    struct PanelSendStatus { std::string state, messageId, error; int64_t at = 0; };
    static std::mutex panelSendMutex;
    static std::map<std::string, PanelSendStatus> panelSends;
    auto setPanelSend = [](const std::string& ref, PanelSendStatus status) {
        status.at = static_cast<int64_t>(std::time(nullptr));
        std::lock_guard lock(panelSendMutex);
        for (auto it = panelSends.begin(); it != panelSends.end();)
            it = status.at - it->second.at > 900 ? panelSends.erase(it) : std::next(it);
        panelSends[ref] = std::move(status);
    };
    // Wraps a send route's reply: answers the request once, and records the
    // outcome of a send it answered as pending.
    struct PanelReply { std::mutex mutex; bool answered = false; std::string ref; CB cb; };
    auto answerPanel = [setPanelSend](const std::shared_ptr<PanelReply>& reply, const PanelOutcome& outcome,
                                      const std::function<void()>& record) {
        std::unique_lock lock(reply->mutex);
        if (reply->answered) {
            if (reply->ref.empty()) return;
            const auto ref = reply->ref;
            lock.unlock();
            setPanelSend(ref, {outcome.error.empty() ? "sent" : (outcome.unconfirmed ? "unconfirmed" : "failed"),
                               outcome.messageId, outcome.error});
            if (outcome.error.empty() && !outcome.recorded) record();
            return;
        }
        reply->answered = true;
        auto cb = std::move(reply->cb);
        if (!outcome.error.empty()) {
            lock.unlock();
            jsonReply(fail(outcome.error), std::move(cb));
            return;
        }
        if (outcome.pending) {
            reply->ref = drogon::utils::getUuid();
            const auto ref = reply->ref;
            lock.unlock();
            setPanelSend(ref, {"pending", {}, {}});
            jsonReply(ok(J{{"pending", true}, {"ref", ref}}), std::move(cb));
            return;
        }
        lock.unlock();
        if (!outcome.recorded) record();
        jsonReply(ok(J{{"msgId", outcome.messageId}}), std::move(cb));
    };
    app.registerHandler("/api/chat/outgoing/{1}",
        [](Req, CB&& cb, const std::string& ref) {
        PanelSendStatus status{"unknown", {}, {}, 0};
        {
            std::lock_guard lock(panelSendMutex);
            const auto found = panelSends.find(ref);
            if (found != panelSends.end()) status = found->second;
        }
        jsonReply(ok(J{{"state", status.state}, {"msgId", status.messageId}, {"error", status.error}}), std::move(cb));
    }, {drogon::Get});

    // GET/POST /api/groups/{platform}/{groupId}/messages — simulated chat window.
    app.registerHandler("/api/groups/{1}/{2}/messages",
        [&adapterMgr, &db, &cfg, &cmdRouter, sendPanelMessage, answerPanel](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            std::string key = plat + ":" + gid;
            if (req->method() == drogon::Post) {
                DICE_LOG_INFO("Web simulated group chat: platform={}, group={}, bodySize={}", plat, gid, req->body().size());
                auto j = J::parse(req->body(), nullptr, false);
                if (!j.is_object()) { jsonReply(fail("invalid JSON request"), std::move(cb)); return; }
                std::string text = j.value("text", "");
                std::string adapterAccount = j.value("adapterAccount", std::string());
                std::string endpointId = j.value("endpointId", std::string());
                if (text.empty()) { jsonReply(fail("empty"), std::move(cb)); return; }
                auto a = pickAdapter(adapterMgr, plat, adapterAccount);
                if (!a) { jsonReply(fail("no connected adapter"), std::move(cb)); return; }
                // QQ Official bindings are keyed by AppID, while the WebUI
                // sends the adapter's internal id.  Always translate to AppID
                // so the identity-endpoint lookup can match.
                if (plat == "qq_official") {
                    if (auto official = std::dynamic_pointer_cast<QQOfficialAdapter>(a)) adapterAccount = official->appId();
                }
                const auto targetId = selectedTransportEndpoint(db, gid, plat, adapterAccount, endpointId,
                                                                identity::Kind::Group);
                if (targetId.empty()) {
                    jsonReply(fail("selected adapter is not bound to this group"), std::move(cb));
                    return;
                }
                auto reply = std::make_shared<PanelReply>();
                reply->cb = std::move(cb);
                sendPanelMessage(a, targetId, MessageType::kGroup, text, j.value("replyTo", std::string()),
                    [reply, answerPanel, a, key, plat, gid, &db, &cfg, &cmdRouter](const PanelOutcome& outcome) {
                        answerPanel(reply, outcome, [&] {
                            const auto me = a->getLoginName().empty() ? std::string("\xe9\xaa\xb0\xe5\xa8\x98") : a->getLoginName();
                            GroupChatLog::instance().add(key, me, a->getLoginId(), outcome.displayed, true, outcome.messageId, a->id());
                            if (auto* cst = chat_persistence::enabledFor(cfg, cmdRouter, plat, a->id(), gid)
                                    ? db.getChatStorage() : nullptr) {
                                try {
                                    ChatMsgRow r; r.platform = plat; r.adapterId = a->id(); r.groupId = gid;
                                    r.msgId = outcome.messageId; r.userId = a->getLoginId(); r.sender = me; r.content = outcome.displayed;
                                    r.self = 1; r.time = static_cast<int64_t>(std::time(nullptr));
                                    cst->insert(r);
                                } catch (...) {}
                            }
                        });
                    });
            } else {
                jsonReply(ok(chat_history::read(db, plat, gid,
                    req->getParameter("adapterAccount"), req->getParameter("aroundMessageId"),
                    req->getParameter("includeQuotes") == "1")), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});

    // 玩家详情里的私聊模拟聊天。复用群聊的 chat.db 行格式，但用
    // private:<用户号> 作用域区分每一位玩家；发送走适配器的私聊接口。
    app.registerHandler("/api/players/{1}/{2}/messages",
        [&adapterMgr, &db, &cfg, sendPanelMessage, answerPanel](Req req, CB&& cb, const std::string& plat, const std::string& uid) {
        try {
            const std::string scope = "private:" + uid;
            if (req->method() == drogon::Post) {
                DICE_LOG_INFO("Web simulated private chat: platform={}, user={}, bodySize={}", plat, uid, req->body().size());
                auto j = J::parse(req->body(), nullptr, false);
                if (!j.is_object()) { jsonReply(fail("invalid JSON request"), std::move(cb)); return; }
                std::string text = j.value("text", "");
                std::string adapterAccount = j.value("adapterAccount", std::string());
                std::string endpointId = j.value("endpointId", std::string());
                if (text.empty()) { jsonReply(fail("empty"), std::move(cb)); return; }
                auto a = pickAdapter(adapterMgr, plat, adapterAccount);
                if (!a) { jsonReply(fail("no connected adapter"), std::move(cb)); return; }
                if (plat == "qq_official") {
                    if (auto official = std::dynamic_pointer_cast<QQOfficialAdapter>(a)) adapterAccount = official->appId();
                }
                const auto targetId = selectedTransportEndpoint(db, uid, plat, adapterAccount, endpointId,
                                                                identity::Kind::User);
                if (targetId.empty()) {
                    jsonReply(fail("selected adapter is not bound to this user"), std::move(cb));
                    return;
                }
                auto reply = std::make_shared<PanelReply>();
                reply->cb = std::move(cb);
                sendPanelMessage(a, targetId, MessageType::kPrivate, text, j.value("replyTo", std::string()),
                    [reply, answerPanel, a, plat, scope, &db, &cfg](const PanelOutcome& outcome) {
                        answerPanel(reply, outcome, [&] {
                            const auto me = a->getLoginName().empty() ? std::string("\xe9\xaa\xb0\xe5\xa8\x98") : a->getLoginName();
                            GroupChatLog::instance().add(plat + ":" + scope, me, a->getLoginId(), outcome.displayed, true, outcome.messageId, a->id());
                            if (auto* cst = chat_persistence::configured(cfg, plat, a->id()) ? db.getChatStorage() : nullptr) {
                                try {
                                    ChatMsgRow r; r.platform = plat; r.adapterId = a->id(); r.groupId = scope;
                                    r.msgId = outcome.messageId; r.userId = a->getLoginId();
                                    r.sender = me;
                                    r.content = outcome.displayed; r.self = 1; r.time = static_cast<int64_t>(std::time(nullptr));
                                    cst->insert(r);
                                } catch (...) {}
                            }
                        });
                    });
            } else {
                jsonReply(ok(chat_history::read(db, plat, scope,
                    req->getParameter("adapterAccount"), req->getParameter("aroundMessageId"),
                    req->getParameter("includeQuotes") == "1")), std::move(cb));
            }
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Post});

    // 模拟聊天发送戳一戳（NapCat group_poke）。
    app.registerHandler("/api/groups/{1}/{2}/poke",
        [&adapterMgr](Req req, CB&& cb, const std::string& plat, const std::string& gid) {
        try {
            auto j = J::parse(req->body());
            std::string uid = j.value("userId", std::string());
            if (uid.empty()) { jsonReply(fail("userId required"), std::move(cb)); return; }
            auto a = pickAdapter(adapterMgr, plat);
            if (!a) { jsonReply(fail("no connected adapter"), std::move(cb)); return; }
            a->sendGroupPoke(gid, uid);
            jsonReply(ok(J{{"poked", uid}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // 向平台（NapCat）拉取本群历史消息 → 异步经 kGroupHistory 事件去重入库。
    app.registerHandler("/api/groups/{1}/{2}/fetch-history",
        [&adapterMgr](Req, CB&& cb, const std::string& plat, const std::string& gid) {
        auto a = pickAdapter(adapterMgr, plat);
        if (!a) { jsonReply(fail("no connected adapter"), std::move(cb)); return; }
        a->requestGroupHistory(gid, 50);
        jsonReply(ok(J{{"requested", true}}), std::move(cb));
    }, {drogon::Post});

    // 用户群设置（group=群号，enforce=群内无人在用户群时自动退群，invite=新好友私聊邀请）。
    app.registerHandler("/api/system/user-group", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                if (j.contains("group"))   cfg.set<std::string>("dice/user_group", j["group"].get<std::string>());
                if (j.contains("enforce")) cfg.set<bool>("dice/user_group_enforce", j["enforce"].get<bool>());
                if (j.contains("invite"))  cfg.set<bool>("dice/user_group_invite", j["invite"].get<bool>());
                cfg.save();
            }
            jsonReply(ok(J{
                {"group", cfg.get<std::string>("dice/user_group", std::string())},
                {"enforce", cfg.get<bool>("dice/user_group_enforce", false)},
                {"invite", cfg.get<bool>("dice/user_group_invite", true)}
            }), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // Record retention is independent of destructive platform actions.
    app.registerHandler("/api/system/friend-clean", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                const auto next = auto_cleanup::patched(cfg.get<J>("dice", J::object()), J::parse(req->body()));
                if (!cfg.setAndSave("dice", next)) throw std::runtime_error("无法保存清理设置");
            }
            jsonReply(ok(J{
                {"days", cfg.get<int>("dice/friend_clean_days", 0)},
                {"groupDays", cfg.get<int>("dice/group_clean_days", 0)},
                {"userRecordDays", cfg.get<int>("dice/user_record_days", 0)},
                {"groupRecordDays", cfg.get<int>("dice/group_record_days", 0)},
                {"groupLimit", cfg.get<int>("dice/group_clear_limit", 20)},
                {"maxGroupSize", cfg.get<int>("dice/max_group_size", 0)}
            }), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put, drogon::Get});

    // 玩家管理页「删除好友」。官方 QQ 没有该接口；绑定为真实 QQ 后只允许
    // 通过已验证好友关系的 OneBot 适配器操作，避免 OpenID 伪绑定越权。
    app.registerHandler("/api/players/{1}/{2}/delete-friend",
        [&adapterMgr](Req, CB&& cb, const std::string& plat, const std::string& uid) {
        auto canDelete = [&](const AdapterPtr& a) {
            return a && a->isConnected() && a->capabilities().value("friend_delete", false);
        };
        AdapterPtr a;
        if (plat == "qq_official") {
            if (!identity::BindingStore::isRealQQ(uid)) {
                jsonReply(fail("QQ Official user is not bound to a real QQ friend"), std::move(cb)); return;
            }
            for (auto& candidate : adapterMgr.allAdapters()) {
                if (!canDelete(candidate) || (candidate->platform() != "onebot_v11" && candidate->platform() != "milky")) continue;
                const auto list = candidate->getFriendList();
                if (std::find(list.begin(), list.end(), uid) != list.end()) { a = candidate; break; }
            }
            if (!a) { jsonReply(fail("bound real QQ is not a verified OneBot friend"), std::move(cb)); return; }
        } else {
            a = pickAdapter(adapterMgr, plat);
            if (!canDelete(a)) { jsonReply(fail("adapter does not support deleting friends"), std::move(cb)); return; }
            const auto list = a->getFriendList();
            if (!list.empty() && std::find(list.begin(), list.end(), uid) == list.end()) {
                jsonReply(fail("user is not a friend of this adapter"), std::move(cb)); return;
            }
        }
        a->deleteFriend(uid);
        jsonReply(ok(J{{"deleted", uid}}), std::move(cb));
    }, {drogon::Post});

    // 聊天记录保留天数（0 = 永久保留，不自动清理）。
    app.registerHandler("/api/system/chat-config", [&cfg](Req req, CB&& cb) {
        try {
            if (req->method() == drogon::Put) {
                auto j = J::parse(req->body());
                if (j.contains("retentionDays")) {
                    int d = j["retentionDays"].get<int>();
                    if (d < 0) d = 0; if (d > 3650) d = 3650;
                    cfg.set<int>("dice/chat_retention_days", d);
                    cfg.save();
                }
            }
            jsonReply(ok(J{{"retentionDays", cfg.get<int>("dice/chat_retention_days", 7)}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Get, drogon::Put});

    // ═══ Causal Rule Engine API ═══════════════════════════

    // List all causal rules
    app.registerHandler("/api/causal/rules", [&causalMgr](Req, CB&& cb) {
        J arr = J::array();
        for (auto& r : *causalMgr.listRules()) arr.push_back(r.toJSON());
        jsonReply(ok(arr), std::move(cb));
    }, {drogon::Get});

    // Create a causal rule
    app.registerHandler("/api/causal/rules", [&causalMgr](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            auto rule = dice::CausalRule::fromJSON(j);
            int id = causalMgr.addRule(rule);
            if (id < 0) { jsonReply(fail("failed to create rule"), std::move(cb)); return; }
            jsonReply(ok(J{{"id", id}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Update a causal rule
    app.registerHandler("/api/causal/rules/{1}", [&causalMgr](Req req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            auto j = J::parse(req->body());
            auto rule = dice::CausalRule::fromJSON(j);
            rule.id = id;
            if (!causalMgr.updateRule(id, rule)) { jsonReply(fail("rule not found or update failed"), std::move(cb)); return; }
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put});

    // Delete a causal rule
    app.registerHandler("/api/causal/rules/{1}", [&causalMgr](Req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            if (!causalMgr.deleteRule(id)) { jsonReply(fail("rule not found"), std::move(cb)); return; }
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Delete});

    // Toggle a causal rule
    app.registerHandler("/api/causal/rules/{1}/toggle", [&causalMgr](Req, CB&& cb, const std::string& idStr) {
        try {
            int id = std::stoi(idStr);
            if (!causalMgr.toggleRule(id)) { jsonReply(fail("rule not found"), std::move(cb)); return; }
            auto r = causalMgr.getRuleById(id);
            jsonReply(ok(J{{"enabled", r ? r->enabled : false}}), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // Test a causal rule match (dry-run, no cooldown/counter side effects)
    app.registerHandler("/api/causal/rules/test", [&causalMgr, &cmdRouter](Req req, CB&& cb) {
        try {
            auto j = J::parse(req->body());
            std::string msg = j.value("msg", "");
            std::string userId = j.value("userId", "");
            std::string groupId = j.value("groupId", "");
            std::string nick = j.value("nick", std::string("TestUser"));
            auto result = j.contains("rule")
                ? causalMgr.testDraft(dice::CausalRule::fromJSON(j.at("rule")), msg, userId, groupId, nick)
                : causalMgr.matchAndExecute(msg, userId, groupId, nick, true);
            J data;
            data["matched"] = result.matched;
            Message preview;
            preview.content = msg;
            preview.senderId = userId;
            preview.senderName = nick;
            preview.targetId = groupId.empty() ? userId : groupId;
            preview.type = groupId.empty() ? MessageType::kPrivate : MessageType::kGroup;
            data["reply"] = result.matched
                ? cmdRouter.renderReplyWithGroups(preview, result.reply, result.captures) : "";
            data["ruleId"] = result.ruleId;
            data["ruleName"] = result.ruleName;
            data["draftTested"] = j.contains("rule");
            auto changes = J::array();
            for (auto& cc : result.counterChanges) {
                changes.push_back(J{{"name", cc.name}, {"oldValue", cc.oldValue}, {"newValue", cc.newValue}});
            }
            data["counterChanges"] = changes;
            jsonReply(ok(data), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Post});

    // List all counters
    app.registerHandler("/api/counters", [&counterStore](Req, CB&& cb) {
        auto entries = counterStore.listAll();
        J arr = J::array();
        for (auto& e : entries) {
            arr.push_back(J{
                {"key", e.key}, {"value", e.value}, {"updatedAt", e.updatedAt},
                {"ruleId", e.ruleId}, {"counterName", e.counterName},
                {"scope", e.scope}, {"scopeId", e.scopeId}
            });
        }
        jsonReply(ok(arr), std::move(cb));
    }, {drogon::Get});

    // Update a counter value
    app.registerHandler("/api/counters/{1}", [&counterStore](Req req, CB&& cb, const std::string& key) {
        try {
            auto j = J::parse(req->body());
            int value = j.value("value", 0);
            counterStore.set(key, value);
            jsonReply(ok(nullptr), std::move(cb));
        } catch (const std::exception& e) { jsonReply(fail(e.what()), std::move(cb)); }
    }, {drogon::Put});

    // Reset/delete a counter
    app.registerHandler("/api/counters/{1}", [&counterStore](Req, CB&& cb, const std::string& key) {
        counterStore.reset(key);
        jsonReply(ok(nullptr), std::move(cb));
    }, {drogon::Delete});

    // Clear all cooldowns (admin utility)
    app.registerHandler("/api/causal/cooldowns/clear", [&cooldownMgr](Req, CB&& cb) {
        cooldownMgr.clearAll();
        jsonReply(ok(nullptr), std::move(cb));
    }, {drogon::Post});
}

} // namespace dice::api
