#include "core/mod/js_plugin_manager.h"
#include "adapter/adapter_interface.h"
#include "core/identity/seal_id.h"
#include "core/plugin_command_priority.h"
#include "common/logger.h"
#include "common/utils.h"

#include <nlohmann/json.hpp>
#include <sqlite3.h>
#include <fstream>
#include <filesystem>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <regex>
#include <openssl/evp.h>
#include <ctime>
#include <mutex>
#include <drogon/WebSocketClient.h>
#include <drogon/HttpRequest.h>
#include "common/subprocess.h"
#include "service/image_resource_service.h"
#include "storage/gb18030_decode.h"

namespace fs = std::filesystem;
using nlohmann::json;

namespace dice {

// 路径 → UTF-8 窄串：Windows 上 path::string() 走 ANSI 代码页，文件名含 GBK 无映射
// 字符（emoji 等）会抛 system_error（Server 2012/2016 启动崩溃根因）。u8string 永不抛。
static inline std::string dnx_u8str(const std::filesystem::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

// ─── helpers ─────────────────────────────────────────────────
static std::string b64decode(const std::string& in);   // 定义见 base64 段
static std::string varKeyOf(JSContext*, JSValueConst, const std::string&);   // 定义见 jsFormat 段
static JsPluginManager* mgrOf(JSContext* ctx) {
    return static_cast<JsPluginManager*>(JS_GetContextOpaque(ctx));
}
static std::string toStr(JSContext* ctx, JSValueConst v) {
    const char* s = JS_ToCString(ctx, v);
    std::string out = s ? s : "";
    if (s) JS_FreeCString(ctx, s);
    return out;
}
static std::string getStrProp(JSContext* ctx, JSValueConst obj, const char* key) {
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    std::string s = toStr(ctx, v);
    JS_FreeValue(ctx, v);
    return s;
}

static std::string jsErrorDetails(JSContext* ctx, JSValueConst error) {
    if (ScriptExecution::expired()) return "插件执行超时，已中断本次操作（重载后可重新启用）";
    const char* raw = JS_ToCString(ctx, error);
    const std::string message = raw ? raw : "JavaScript exception (message conversion failed)";
    if (raw) JS_FreeCString(ctx, raw);
    else JS_FreeValue(ctx, JS_GetException(ctx));
    if (!JS_IsObject(error)) return message;
    JSValue stack = JS_GetPropertyStr(ctx, error, "stack");
    if (JS_IsException(stack)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return message;
    }
    const auto trace = JS_IsString(stack) ? toStr(ctx, stack) : std::string();
    JS_FreeValue(ctx, stack);
    return trace.empty() ? message : message + "\n" + trace;
}
static bool logRejectedPromise(JSContext* ctx, JSValueConst value, std::string_view step) {
    if (JS_PromiseState(ctx, value) != JS_PROMISE_REJECTED) return false;
    JSValue error = JS_PromiseResult(ctx, value);
    logPluginFailure(std::string(step) + "（异步）", jsErrorDetails(ctx, error));
    JS_FreeValue(ctx, error);
    return true;
}

// Wrap @p value in an already-resolved Promise (takes ownership of value).
// Used by fetch()/Response.json()/.text(): the HTTP call is synchronous, so we
// hand back resolved promises and let drainJobs() run any `await` continuations.
static JSValue makeResolvedPromise(JSContext* ctx, JSValue value) {
    JSValue funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, funcs);
    JSValue r = JS_Call(ctx, funcs[0], JS_UNDEFINED, 1, (JSValueConst*)&value);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, funcs[0]);
    JS_FreeValue(ctx, funcs[1]);
    JS_FreeValue(ctx, value);
    return promise;
}
static JSValue makeRejectedPromise(JSContext* ctx, const char* msg) {
    JSValue funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, funcs);
    JSValue err = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, err, "message", JS_NewString(ctx, msg));
    JSValue r = JS_Call(ctx, funcs[1], JS_UNDEFINED, 1, (JSValueConst*)&err);
    JS_FreeValue(ctx, r);
    JS_FreeValue(ctx, funcs[0]);
    JS_FreeValue(ctx, funcs[1]);
    JS_FreeValue(ctx, err);
    return promise;
}

// Response.text() → Promise<string> resolving to the stored body.
static JSValue jsRespText(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    std::string body = getStrProp(ctx, this_val, "_body");
    return makeResolvedPromise(ctx, JS_NewString(ctx, body.c_str()));
}
// Response.json() → Promise<any> resolving to JSON.parse(body) (rejects on parse error).
static JSValue jsRespJson(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    std::string body = getStrProp(ctx, this_val, "_body");
    JSValue parsed = JS_ParseJSON(ctx, body.c_str(), body.size(), "<fetch>");
    if (JS_IsException(parsed)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return makeRejectedPromise(ctx, "fetch: invalid JSON body");
    }
    return makeResolvedPromise(ctx, parsed);
}

// Global fetch(url, opts?) — SealDice/standard Fetch-style. Returns a resolved
// Promise of a Response { ok, status, text(), json() }. The HTTP request is done
// synchronously (blocking) via the injected, gated httpFetch (curl + whitelist).
static JSValue jsFetch(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 1) return makeRejectedPromise(ctx, "fetch: missing url");
    std::string url = toStr(ctx, argv[0]);
    std::string method = "GET", body, headerLines;
    if (argc >= 2 && JS_IsObject(argv[1])) {
        JSValue mv = JS_GetPropertyStr(ctx, argv[1], "method");
        if (JS_IsString(mv)) method = toStr(ctx, mv);
        JS_FreeValue(ctx, mv);
        JSValue bv = JS_GetPropertyStr(ctx, argv[1], "body");
        if (JS_IsString(bv)) body = toStr(ctx, bv);
        else if (JS_IsObject(bv)) {  // tolerate non-string bodies → JSON
            JSValue s = JS_JSONStringify(ctx, bv, JS_UNDEFINED, JS_UNDEFINED);
            if (JS_IsString(s)) body = toStr(ctx, s);
            JS_FreeValue(ctx, s);
        }
        JS_FreeValue(ctx, bv);
        JSValue hv = JS_GetPropertyStr(ctx, argv[1], "headers");
        if (JS_IsObject(hv)) {
            JSPropertyEnum* tab = nullptr; uint32_t len = 0;
            if (JS_GetOwnPropertyNames(ctx, &tab, &len, hv, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue key = JS_AtomToString(ctx, tab[i].atom);
                    JSValue val = JS_GetProperty(ctx, hv, tab[i].atom);
                    std::string k = toStr(ctx, key), v = toStr(ctx, val);
                    if (!k.empty()) headerLines += k + ": " + v + "\n";
                    JS_FreeValue(ctx, key); JS_FreeValue(ctx, val);
                    JS_FreeAtom(ctx, tab[i].atom);
                }
                js_free(ctx, tab);
            }
        }
        JS_FreeValue(ctx, hv);
    }

    int status = 0;
    std::string resp = m->httpFetch(method, url, headerLines, body, status);
    if (status == 0) return makeRejectedPromise(ctx, "fetch: request blocked or failed (check 外置API开关/白名单)");

    JSValue r = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, r, "ok", JS_NewBool(ctx, status >= 200 && status < 300));
    JS_SetPropertyStr(ctx, r, "status", JS_NewInt32(ctx, status));
    JS_SetPropertyStr(ctx, r, "statusText", JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, r, "_body", JS_NewString(ctx, resp.c_str()));
    JS_SetPropertyStr(ctx, r, "text", JS_NewCFunction(ctx, jsRespText, "text", 0));
    JS_SetPropertyStr(ctx, r, "json", JS_NewCFunction(ctx, jsRespJson, "json", 0));
    return makeResolvedPromise(ctx, r);
}

// ─── native functions exposed to JS ──────────────────────────
static JSValue jsStorageSet(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue jsStorageGet(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

static JSValue jsConsoleLog(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv, int level) {
    auto* manager = mgrOf(ctx);
    ProcessingScope logScope(manager ? manager->loggingContextForCall() : activeProcessingContext);
    std::string line;
    for (int i = 0; i < argc; ++i) { if (i) line += ' '; line += toStr(ctx, argv[i]); }
    logPluginText(static_cast<LogLevel>(level), line);
    return JS_UNDEFINED;
}
// Read ctx.<obj>.<key> (e.g. ctx.endPoint.platform / ctx.group.groupId / ctx.player.userId).
static std::string ctxStr(JSContext* ctx, JSValueConst c, const char* obj, const char* key) {
    JSValue o = JS_GetPropertyStr(ctx, c, obj);
    std::string s = getStrProp(ctx, o, key);
    JS_FreeValue(ctx, o);
    return s;
}
static std::string optionalString(JSContext* ctx, JSValueConst obj, const char* key) {
    if (!JS_IsObject(obj)) return {};
    JSValue v = JS_GetPropertyStr(ctx, obj, key);
    auto result = JS_IsString(v) ? toStr(ctx, v) : std::string();
    JS_FreeValue(ctx, v);
    return result;
}
static std::string messageField(const Message& msg, const char* key, const std::string& fallback = {}) {
    if (!msg.extra.is_object()) return fallback;
    const auto it = msg.extra.find(key);
    return it != msg.extra.end() && it->is_string() ? it->get<std::string>() : fallback;
}
static identity::SealAddress addressOf(const Message& msg) {
    auto bot = messageField(msg, "official_bot_uin");
    if (bot.empty()) bot = messageField(msg, "official_bot_id", msg.selfId);
    return {msg.platform, bot, messageField(msg, "guild_id"), msg.type == MessageType::kChannel};
}
static std::string mentionId(const Message& msg, size_t pos) {
    const auto address = addressOf(msg);
    if (!msg.selfId.empty() && msg.atList[pos] == msg.selfId) return address.self(msg.selfId);
    if (msg.atList[pos] == "all") return "all";
    if (msg.extra.is_object()) {
        auto it = msg.extra.find("__identity_native_mentions");
        if (it != msg.extra.end() && it->is_array() && pos < it->size() && (*it)[pos].is_string())
            return address.id((*it)[pos].get<std::string>(), false);
    }
    return address.id(msg.atList[pos], false);
}
static std::string transportOf(JSContext* ctx, JSValueConst obj) {
    JSValue ep = JS_GetPropertyStr(ctx, obj, "endPoint");
    auto platform = optionalString(ctx, ep, "_transport");
    if (platform.empty()) platform = optionalString(ctx, ep, "platform");
    JS_FreeValue(ctx, ep);
    return platform;
}
static std::string publicTarget(JSContext* ctx, JSValueConst obj, const std::string& value, bool group) {
    if (value.empty() || value == "undefined" || value == "null") return {};
    if (value.find(':') == std::string::npos) return value; // existing Next plugin
    JSValue ep = JS_GetPropertyStr(ctx, obj, "endPoint");
    const auto adapter = optionalString(ctx, ep, "id");
    identity::SealAddress addr{transportOf(ctx, obj), optionalString(ctx, ep, "_bot"), optionalString(ctx, ep, "_guild"),
        optionalString(ctx, ep, "_channel") == "1"};
    JS_FreeValue(ctx, ep);
    const std::string alias = group ? "UnionID-Group:" : "UnionID:";
    auto* m = mgrOf(ctx);
    if (value.starts_with(alias)) return m->publicId(addr.platform, adapter, value.substr(alias.size()), group, true);
    if (addr.name() != "QQ") {
        const std::string qq = group ? "QQ-Group:" : "QQ:";
        if (value.starts_with(qq)) return m->publicId(addr.platform, adapter, value, group, true);
        if (group && value.starts_with("QQGroup:")) return m->publicId(addr.platform, adapter, value, true, true);
    } else if (group && value.starts_with("QQGroup:")) {
        return value.substr(8);
    }
    if (!group && addr.name() == "OpenQQ" && value == addr.self(addr.bot)) return addr.bot;
    const auto prefix = addr.prefix(group);
    if (prefix.empty() || !value.starts_with(prefix) || value.size() == prefix.size()) return {};
    return m->publicId(addr.platform, adapter, value.substr(prefix.size()), group, false);
}
// Extract the reply target (platform / private / group / user) from ctx(argv0)+msg(argv1).
static void replyTarget(JSContext* ctx, JSValueConst msg, JSValueConst cctx,
                        std::string& platform, bool& isPrivate, std::string& gid, std::string& uid) {
    platform = transportOf(ctx, cctx);
    isPrivate = getStrProp(ctx, msg, "messageType") == "private";
    gid = getStrProp(ctx, msg, "groupId");
    JSValue sender = JS_GetPropertyStr(ctx, msg, "sender");
    uid = getStrProp(ctx, sender, "userId");
    JS_FreeValue(ctx, sender);
    // seal.newMessage()/createTempCtx() 构造的临时消息可能没有 sender，
    // 此时以 ctx.player 为目标，符合 replyPerson 的私聊语义。
    if (uid.empty() || uid == "undefined") {
        JSValue player = JS_GetPropertyStr(ctx, cctx, "player");
        uid = getStrProp(ctx, player, "userId");
        JS_FreeValue(ctx, player);
    }
    gid = publicTarget(ctx, cctx, gid, true);
    uid = publicTarget(ctx, cctx, uid, false);
}
// Shared reply: during a message turn → accumulate (returned by handle); from a
// fired timer / async callback → send immediately via the injected sender.
static JSValue jsReplyCommon(JSContext* ctx, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 3) return JS_UNDEFINED;
    ProcessingScope logScope(m->loggingContextForCall());
    std::string text = toStr(ctx, argv[2]);
    const bool privateMsg = optionalString(ctx, argv[1], "messageType") == "private";
    JSValue origin = JS_GetPropertyStr(ctx, argv[0], "_replyTarget");
    const bool hasOrigin = JS_IsString(origin);
    const auto current = hasOrigin ? toStr(ctx, origin) : std::string();
    JS_FreeValue(ctx, origin);
    JSValue sender = JS_GetPropertyStr(ctx, argv[1], "sender");
    const auto requested = privateMsg ? optionalString(ctx, sender, "userId") : optionalString(ctx, argv[1], "groupId");
    JS_FreeValue(ctx, sender);
    if (m->capturing() && hasOrigin && current == requested) { m->appendReply(text); return JS_UNDEFINED; }
    std::string platform, gid, uid; bool isPriv = false;
    replyTarget(ctx, argv[1], argv[0], platform, isPriv, gid, uid);
    m->routeReply(ctxStr(ctx, argv[0], "endPoint", "id"), platform, isPriv, gid, uid, text);
    return JS_UNDEFINED;
}
static JSValue jsReplyToSender(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    return jsReplyCommon(ctx, argc, argv);
}
// seal.memberBan(ctx, groupId, userId, duration) / seal.memberKick(ctx, groupId, userId)
static JSValue jsMemberBan(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (m && argc >= 3) {
        int64_t dur = 0; if (argc >= 4) JS_ToInt64(ctx, &dur, argv[3]);
        m->groupAdmin(ctxStr(ctx, argv[0], "endPoint", "id"), transportOf(ctx, argv[0]), "ban",
                      publicTarget(ctx, argv[0], toStr(ctx, argv[1]), true), publicTarget(ctx, argv[0], toStr(ctx, argv[2]), false), dur, "");
    }
    return JS_UNDEFINED;
}
static JSValue jsMemberKick(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (m && argc >= 3)
        m->groupAdmin(ctxStr(ctx, argv[0], "endPoint", "id"), transportOf(ctx, argv[0]), "kick",
                      publicTarget(ctx, argv[0], toStr(ctx, argv[1]), true), publicTarget(ctx, argv[0], toStr(ctx, argv[2]), false), 0, "");
    return JS_UNDEFINED;
}
// dicenext.setGroupAddRequest(ctx, flag, subType, approve, reason?)
// dicenext.setGroupAddRequest(ctx, event, approve, reason?)
// 海豹 JS 没有入群审批接口，因此挂在 dicenext 而不是 seal 上。
// event 是 onGroupRequest 回调里的 {flag, subType, ...}。
static JSValue jsSetGroupAddRequest(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 3) return JS_UNDEFINED;
    const std::string platform = argc >= 1 ? transportOf(ctx, argv[0]) : std::string();
    const std::string adapterId = argc >= 1 ? ctxStr(ctx, argv[0], "endPoint", "id") : std::string();
    std::string flag, subType, reason;
    bool approve = false;
    if (JS_IsObject(argv[1]) && !JS_IsString(argv[1]) && !JS_IsArray(argv[1])) {
        flag = getStrProp(ctx, argv[1], "flag");
        subType = getStrProp(ctx, argv[1], "subType");
        if (subType.empty()) subType = getStrProp(ctx, argv[1], "sub_type");
        approve = JS_ToBool(ctx, argv[2]);
        if (argc >= 4) reason = toStr(ctx, argv[3]);
    } else {
        flag = toStr(ctx, argv[1]);
        subType = toStr(ctx, argv[2]);
        if (argc >= 4) approve = JS_ToBool(ctx, argv[3]);
        if (argc >= 5) reason = toStr(ctx, argv[4]);
    }
    if (subType.empty()) subType = "add";
    if (flag.empty()) return JS_UNDEFINED;
    m->submitGroupRequest(adapterId, platform, flag, subType, approve, reason);
    return JS_UNDEFINED;
}
// dicenext.setFriendAddRequest(ctx, event, approve, reason?)
// dicenext.setFriendAddRequest(ctx, flag, approve, reason?)
// 跟随 Lua：只能否决。approve=true 会被忽略，好友申请仍走宿主 friend_policy。
static JSValue jsSetFriendAddRequest(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 3) return JS_UNDEFINED;
    const std::string platform = transportOf(ctx, argv[0]);
    const std::string adapterId = ctxStr(ctx, argv[0], "endPoint", "id");
    std::string flag, reason;
    bool approve = false;
    if (JS_IsObject(argv[1]) && !JS_IsString(argv[1]) && !JS_IsArray(argv[1])) {
        flag = getStrProp(ctx, argv[1], "flag");
        approve = JS_ToBool(ctx, argv[2]);
        if (argc >= 4) reason = toStr(ctx, argv[3]);
    } else {
        flag = toStr(ctx, argv[1]);
        approve = JS_ToBool(ctx, argv[2]);
        if (argc >= 4) reason = toStr(ctx, argv[3]);
    }
    if (flag.empty()) return JS_UNDEFINED;
    m->submitFriendRequest(adapterId, platform, flag, approve, reason);
    return JS_UNDEFINED;
}
// seal.setPlayerGroupCard(ctx, template) — set the SENDER's group card.
static JSValue jsSetPlayerGroupCard(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (m && argc >= 2) {
        // 跳过 undefined/null/空：海豹插件常传 ctx.player.autoSetNameTemplate（玩家未设
        // 自动名片时为空），我们若直接写就会把群名片设成字面 "undefined"（实测踩坑）。
        if (JS_IsUndefined(argv[1]) || JS_IsNull(argv[1])) return JS_UNDEFINED;
        std::string card = toStr(ctx, argv[1]);
        if (card.empty() || card == "undefined") return JS_UNDEFINED;
        m->groupAdmin(ctxStr(ctx, argv[0], "endPoint", "id"), transportOf(ctx, argv[0]), "card",
                      publicTarget(ctx, argv[0], ctxStr(ctx, argv[0], "group", "groupId"), true),
                      publicTarget(ctx, argv[0], ctxStr(ctx, argv[0], "player", "userId"), false), 0, card);
    }
    return JS_UNDEFINED;
}
// seal.ban.addBan(ctx,id,place,reason) / addTrust(...) / remove(ctx,id)
static std::string banTarget(JSContext* ctx, JSValueConst obj, const std::string& value) {
    const auto colon = value.find(':');
    if (colon == std::string::npos) return value;
    const auto tag = value.substr(0, colon);
    const bool group = tag.ends_with("-Group") || tag == "QQGroup" || tag.ends_with("-Channel");
    const auto id = publicTarget(ctx, obj, value, group);
    return group && !id.empty() ? "QQ-Group:" + id : id;
}
static JSValue jsBanAdd(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (m && argc >= 2) m->banOp("ban", banTarget(ctx, argv[0], toStr(ctx, argv[1])), argc >= 4 ? toStr(ctx, argv[3]) : "");
    return JS_UNDEFINED;
}
static JSValue jsBanAddTrust(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (m && argc >= 2) m->banOp("trust", banTarget(ctx, argv[0], toStr(ctx, argv[1])), argc >= 4 ? toStr(ctx, argv[3]) : "");
    return JS_UNDEFINED;
}
static JSValue jsBanRemove(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (m && argc >= 2) m->banOp("remove", banTarget(ctx, argv[0], toStr(ctx, argv[1])), "");
    return JS_UNDEFINED;
}
// seal.ban.getList() → 黑白名单条目数组；接 CommandRouter 的 banlist（经 banQuery_ 注入）。
static JSValue jsBanGetList(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    auto* m = mgrOf(ctx);
    std::string j = m ? m->banQuery("list", "") : "";
    if (j.empty()) j = "[]";
    return JS_ParseJSON(ctx, j.c_str(), j.size(), "<ban.getList>");
}
// seal.ban.getUser(id) → 单条（不存在返回 null）。
static JSValue jsBanGetUser(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    std::string id = argc >= 1 ? toStr(ctx, argv[0]) : "";
    std::string j = m ? m->banQuery("user", id) : "";
    if (j.empty()) j = "null";
    return JS_ParseJSON(ctx, j.c_str(), j.size(), "<ban.getUser>");
}
// Real timers — schedule the callback on the host event loop (see addTimer).
static JSValue jsSetTimeout(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewInt32(ctx, 0);
    double ms = 0; if (argc >= 2) JS_ToFloat64(ctx, &ms, argv[1]);
    return JS_NewInt64(ctx, m->addTimer(JS_DupValue(ctx, argv[0]), ms / 1000.0, 0));
}
static JSValue jsSetInterval(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_NewInt32(ctx, 0);
    double ms = 0; if (argc >= 2) JS_ToFloat64(ctx, &ms, argv[1]);
    return JS_NewInt64(ctx, m->addTimer(JS_DupValue(ctx, argv[0]), ms / 1000.0, ms / 1000.0));
}
static JSValue jsClearTimer(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (m && argc >= 1) { int64_t id = 0; JS_ToInt64(ctx, &id, argv[0]); m->clearTimer(id); }
    return JS_UNDEFINED;
}
// seal.ext.registerTask(ext, taskType, value, fn, key, desc, group)
// Supports daily "HH:MM" and a daily-equivalent cron "M H * * *". Built on the
// timer mechanism (a daily task = a timer that re-arms every 24h).
static JSValue jsRegisterTask(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 4 || !JS_IsFunction(ctx, argv[3])) return JS_UNDEFINED;
    std::string taskType = toStr(ctx, argv[1]), value = toStr(ctx, argv[2]);
    int hh = -1, mm = 0;
    if (taskType == "daily") {
        auto c = value.find(':');
        if (c != std::string::npos) { try { hh = std::stoi(value.substr(0, c)); mm = std::stoi(value.substr(c + 1)); } catch (...) {} }
    } else if (taskType == "cron") {
        // best-effort: "M H * * *" → daily at H:M
        std::istringstream iss(value); std::vector<std::string> f; std::string t;
        while (iss >> t) f.push_back(t);
        if (f.size() == 5 && f[2] == "*" && f[3] == "*" && f[4] == "*") {
            try { mm = std::stoi(f[0]); hh = std::stoi(f[1]); } catch (...) { hh = -1; }
        }
    }
    if (hh < 0 || hh > 23 || mm < 0 || mm > 59) {
        DICE_LOG_WARN("[js] registerTask: unsupported taskType/value '{}' '{}' (only daily HH:MM / cron 'M H * * *')", taskType, value);
        return JS_UNDEFINED;
    }
    const std::time_t now = std::time(nullptr);
    std::tm tgt = dice::utils::timezoneTm(now);
    tgt.tm_hour = hh; tgt.tm_min = mm; tgt.tm_sec = 0;
#ifdef _WIN32
    const std::time_t target = _mkgmtime(&tgt) - dice::utils::effectiveTimezoneOffsetMinutes() * 60;
#else
    const std::time_t target = timegm(&tgt) - dice::utils::effectiveTimezoneOffsetMinutes() * 60;
#endif
    double delay = difftime(target, now);
    if (delay <= 0) delay += 86400.0;   // already passed today → tomorrow
    m->addTimer(JS_DupValue(ctx, argv[3]), delay, 86400.0);   // re-arm every 24h
    DICE_LOG_INFO("已注册每日 {:02d}:{:02d} 执行的插件任务（服务器时区）。", hh, mm);
    return JS_UNDEFINED;
}
static JSValue jsExtNew(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JSValue ext = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, ext, "name",    JS_NewString(ctx, argc > 0 ? toStr(ctx, argv[0]).c_str() : ""));
    JS_SetPropertyStr(ctx, ext, "author",  JS_NewString(ctx, argc > 1 ? toStr(ctx, argv[1]).c_str() : ""));
    JS_SetPropertyStr(ctx, ext, "version", JS_NewString(ctx, argc > 2 ? toStr(ctx, argv[2]).c_str() : ""));
    JS_SetPropertyStr(ctx, ext, "cmdMap",  JS_NewObject(ctx));
    JS_SetPropertyStr(ctx, ext, "isLoaded", JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, ext, "storageSet", JS_NewCFunction(ctx, jsStorageSet, "storageSet", 2));
    JS_SetPropertyStr(ctx, ext, "storageGet", JS_NewCFunction(ctx, jsStorageGet, "storageGet", 1));
    return ext;
}
static JSValue jsExtFind(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (m && argc >= 1) return m->findExt(toStr(ctx, argv[0]));  // 按名返回已注册 ext（跨插件协作）
    return JS_NULL;
}
static JSValue jsNewCmdItemInfo(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    JSValue cmd = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, cmd, "name", JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, cmd, "help", JS_NewString(ctx, ""));
    // 海豹 CmdItemInfo 默认字段（插件常读这些做条件判断，缺则 undefined）。
    JS_SetPropertyStr(ctx, cmd, "allowDelegate",           JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, cmd, "disabledInPrivate",       JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, cmd, "enableExecuteTimesParse", JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, cmd, "raw",                     JS_NewBool(ctx, 0));
    JS_SetPropertyStr(ctx, cmd, "checkCurrentBotOn",       JS_NewBool(ctx, 1));
    JS_SetPropertyStr(ctx, cmd, "checkMentionOthers",      JS_NewBool(ctx, 0));
    return cmd;
}
static JSValue jsNewCmdExecuteResult(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JSValue r = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, r, "solved",   JS_NewBool(ctx, argc > 0 ? JS_ToBool(ctx, argv[0]) : 1));
    JS_SetPropertyStr(ctx, r, "showHelp", JS_NewBool(ctx, 0));
    return r;
}
static JSValue jsCmdArgsGetArgN(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    int n = 0;
    if (argc > 0) JS_ToInt32(ctx, &n, argv[0]);
    JSValue args = JS_GetPropertyStr(ctx, this_val, "_args");
    JSValue v = (n >= 1) ? JS_GetPropertyUint32(ctx, args, (uint32_t)(n - 1)) : JS_UNDEFINED;
    std::string s = JS_IsUndefined(v) ? "" : toStr(ctx, v);
    JS_FreeValue(ctx, v);
    JS_FreeValue(ctx, args);
    return JS_NewString(ctx, s.c_str());
}
static JSValue jsCmdArgsGetRestArgsFrom(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    int n = 1; if (argc > 0) JS_ToInt32(ctx, &n, argv[0]); if (n < 1) n = 1;
    JSValue args = JS_GetPropertyStr(ctx, this_val, "_args");
    uint32_t len = 0; { JSValue l = JS_GetPropertyStr(ctx, args, "length"); JS_ToUint32(ctx, &len, l); JS_FreeValue(ctx, l); }
    std::string out;
    for (uint32_t i = (uint32_t)(n - 1); i < len; ++i) {
        JSValue v = JS_GetPropertyUint32(ctx, args, i);
        if (!out.empty()) out += " "; out += toStr(ctx, v); JS_FreeValue(ctx, v);
    }
    JS_FreeValue(ctx, args);
    return JS_NewString(ctx, out.c_str());
}
static JSValue jsCmdArgsIsArgEqual(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    if (argc < 1) return JS_NewBool(ctx, 0);
    int n = 0; JS_ToInt32(ctx, &n, argv[0]);
    JSValue args = JS_GetPropertyStr(ctx, this_val, "_args");
    JSValue av = (n >= 1) ? JS_GetPropertyUint32(ctx, args, (uint32_t)(n - 1)) : JS_UNDEFINED;
    std::string a = JS_IsUndefined(av) ? "" : toStr(ctx, av);
    JS_FreeValue(ctx, av); JS_FreeValue(ctx, args);
    bool eq = false;
    for (int i = 1; i < argc; ++i) if (a == toStr(ctx, argv[i])) { eq = true; break; }
    return JS_NewBool(ctx, eq);
}
static JSValue jsNoop(JSContext* ctx, JSValueConst, int, JSValueConst*) { return JS_NewInt32(ctx, 0); }
static JSValue jsNewMessage(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    JSValue msg = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, msg, "sender", JS_NewObject(ctx));
    return msg;
}
static JSValue jsNewObj(JSContext* ctx, JSValueConst, int, JSValueConst*) { return JS_NewObject(ctx); }
// gameSystem.newTemplate(ByYaml) — 记当前插件为「规则类」，并收集模板原文（JSON/YAML）
// 供宿主解析属性别名/衍生（attribute template 集成）。返回空对象（插件后续 .x 等调用无害）。
static JSValue jsRuleTemplate(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* m = mgrOf(ctx)) {
        m->markCurrentRulePlugin();
        if (argc >= 1 && JS_IsString(argv[0])) {
            const char* s = JS_ToCString(ctx, argv[0]);
            if (s) { m->addGameSystemTemplate(s); JS_FreeCString(ctx, s); }
        }
    }
    return JS_NewObject(ctx);
}
// coc.registerRule — 记当前插件为「规则类」，空操作返回 0。
static JSValue jsRuleRegister(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    if (auto* m = mgrOf(ctx)) m->markCurrentRulePlugin();
    return JS_NewInt32(ctx, 0);
}
// 若第一个参数命中 argv 之一则将其从 _args/args 移除，返回被吃掉的前缀（否则空）。
static std::string chopFirst(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv) {
    JSValue args = JS_GetPropertyStr(ctx, self, "_args");
    uint32_t len = 0; { JSValue l = JS_GetPropertyStr(ctx, args, "length"); JS_ToUint32(ctx, &len, l); JS_FreeValue(ctx, l); }
    std::string matched;
    std::vector<std::string> all;
    for (uint32_t i = 0; i < len; ++i) { JSValue v = JS_GetPropertyUint32(ctx, args, i); all.push_back(toStr(ctx, v)); JS_FreeValue(ctx, v); }
    JS_FreeValue(ctx, args);
    if (!all.empty()) for (int i = 0; i < argc; ++i) if (all[0] == toStr(ctx, argv[i])) { matched = all[0]; break; }
    if (!matched.empty()) {
        JSValue na = JS_NewArray(ctx); std::string joined;
        for (size_t i = 1; i < all.size(); ++i) { JS_SetPropertyUint32(ctx, na, (uint32_t)(i - 1), JS_NewString(ctx, all[i].c_str())); if (!joined.empty()) joined += " "; joined += all[i]; }
        JS_SetPropertyStr(ctx, self, "_args", JS_DupValue(ctx, na));
        JS_SetPropertyStr(ctx, self, "args", na);
        JS_SetPropertyStr(ctx, self, "rawArgs", JS_NewString(ctx, joined.c_str()));
        JS_SetPropertyStr(ctx, self, "cleanArgs", JS_NewString(ctx, joined.c_str()));
    }
    return matched;
}
static JSValue jsChopPrefix(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv) { return JS_NewBool(ctx, !chopFirst(ctx, self, argc, argv).empty()); }
static JSValue jsEatPrefix(JSContext* ctx, JSValueConst self, int argc, JSValueConst* argv) { return JS_NewString(ctx, chopFirst(ctx, self, argc, argv).c_str()); }
// cmdArgs.getKwarg(name) — parse "--name" / "--name=value" from rawArgs. Returns
// {name, value, valueExists} like SealDice, or null if the flag isn't present.
static JSValue jsGetKwarg(JSContext* ctx, JSValueConst thisVal, int argc, JSValueConst* argv) {
    if (argc < 1) return JS_NULL;
    std::string want = toStr(ctx, argv[0]);
    std::string raw = getStrProp(ctx, thisVal, "rawArgs");
    std::istringstream iss(raw);
    std::string tok;
    while (iss >> tok) {
        if (tok.rfind("--", 0) != 0) continue;
        std::string body = tok.substr(2);
        std::string key = body, val; bool hasVal = false;
        if (auto eq = body.find('='); eq != std::string::npos) { key = body.substr(0, eq); val = body.substr(eq + 1); hasVal = true; }
        if (key != want) continue;
        JSValue o = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, o, "name", JS_NewString(ctx, key.c_str()));
        JS_SetPropertyStr(ctx, o, "value", JS_NewString(ctx, val.c_str()));
        JS_SetPropertyStr(ctx, o, "valueExists", JS_NewBool(ctx, hasVal));
        return o;
    }
    return JS_NULL;
}
// getCtxProxyFirst(ctx,cmdArgs) / getCtxProxyAtPos(ctx,cmdArgs,pos)：v1 无真实 @列表，
// 回退为传入的 ctx 自身（多数插件写 getCtxProxyFirst(...) || ctx，能正常工作）。
// getCtxProxyFirst(ctx,msg) / getCtxProxyAtPos(ctx,msg,pos): return a ctx whose
// player is the @'d user (代骰/代查). The @ list rides on ctx._at (set in buildCtxMsg);
// vars/card scope derive from player.userId, so the proxy really targets that user.
static JSValue jsGetCtxProxy(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 1) return JS_NewObject(ctx);
    JSValueConst orig = argv[0];
    int pos = 0;
    if (argc >= 3) { int32_t p = 0; JS_ToInt32(ctx, &p, argv[2]); pos = p; }
    std::string uid;
    JSValue at = JS_GetPropertyStr(ctx, orig, "_at");
    if (JS_IsArray(at)) {
        uint32_t len = 0; { JSValue l = JS_GetPropertyStr(ctx, at, "length"); JS_ToUint32(ctx, &len, l); JS_FreeValue(ctx, l); }
        if (pos >= 0 && (uint32_t)pos < len) { JSValue v = JS_GetPropertyUint32(ctx, at, pos); uid = toStr(ctx, v); JS_FreeValue(ctx, v); }
    }
    JS_FreeValue(ctx, at);
    if (uid.empty()) return JS_DupValue(ctx, orig);   // no @target → fall back to self
    JSValue proxy = JS_NewObject(ctx);
    for (const char* k : {"group", "isPrivate", "privilegeLevel", "endPoint", "isCurGroupBotOn", "_at", "_atNames", "_replyTarget"}) {
        JSValue v = JS_GetPropertyStr(ctx, orig, k);
        if (!JS_IsUndefined(v)) JS_SetPropertyStr(ctx, proxy, k, v); else JS_FreeValue(ctx, v);
    }
    JSValue player = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, player, "userId", JS_NewString(ctx, uid.c_str()));
    std::string name;
    JSValue names = JS_GetPropertyStr(ctx, orig, "_atNames");
    if (JS_IsArray(names)) {
        JSValue value = JS_GetPropertyUint32(ctx, names, pos);
        if (JS_IsString(value)) name = toStr(ctx, value);
        JS_FreeValue(ctx, value);
    }
    JS_FreeValue(ctx, names);
    JS_SetPropertyStr(ctx, player, "name", JS_NewString(ctx, name.empty() ? uid.c_str() : name.c_str()));
    JS_SetPropertyStr(ctx, proxy, "player", player);
    return proxy;
}
static JSValue jsCreateTempCtx(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JSValue c = JS_NewObject(ctx);
    JSValue msg = argc > 1 && JS_IsObject(argv[1]) ? JS_DupValue(ctx, argv[1]) : JS_NewObject(ctx);
    JSValue sender = JS_GetPropertyStr(ctx, msg, "sender");
    JSValue p = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, p, "userId", JS_NewString(ctx, optionalString(ctx, sender, "userId").c_str()));
    JS_SetPropertyStr(ctx, p, "name", JS_NewString(ctx, optionalString(ctx, sender, "nickname").c_str()));
    JS_SetPropertyStr(ctx, c, "player", p);
    JS_FreeValue(ctx, sender);
    JSValue group = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, group, "groupId", JS_NewString(ctx, optionalString(ctx, msg, "groupId").c_str()));
    JS_SetPropertyStr(ctx, c, "group", group);
    JS_SetPropertyStr(ctx, c, "isPrivate", JS_NewBool(ctx, optionalString(ctx, msg, "messageType") == "private"));
    if (argc > 0) JS_SetPropertyStr(ctx, c, "endPoint", JS_DupValue(ctx, argv[0]));
    JS_FreeValue(ctx, msg);
    return c;
}
static JSValue jsExtRegister(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (auto* m = mgrOf(ctx); m && argc > 0) m->registerExt(argv[0]);
    return JS_UNDEFINED;
}

// replyGroup 保持普通回复语义；replyPerson 必须直接投递私聊，不能混进群回复缓冲。
static JSValue jsReplyGroup(JSContext* ctx, JSValueConst t, int argc, JSValueConst* argv) { return jsReplyToSender(ctx, t, argc, argv); }
static JSValue jsReplyPerson(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 3) return JS_UNDEFINED;
    ProcessingScope logScope(m->loggingContextForCall());
    std::string platform, gid, uid; bool ignoredPrivate = false;
    replyTarget(ctx, argv[1], argv[0], platform, ignoredPrivate, gid, uid);
    std::string text = toStr(ctx, argv[2]);
    if (!platform.empty() && !uid.empty() && !text.empty()) {
        m->routeReply(ctxStr(ctx, argv[0], "endPoint", "id"), platform, true, "", uid, text);
        m->markSideEffectReply();
    }
    return JS_UNDEFINED;
}


// ─── G3: seal.base64ToImage(b64) → "file://<temp>/<md5>"（对齐海豹 js_api.go）───
static JSValue jsBase64ToImage(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string b64 = argc > 0 ? toStr(ctx, argv[0]) : "";
    if (auto p = b64.find(";base64,"); p != std::string::npos && b64.rfind("data:", 0) == 0) b64 = b64.substr(p + 8);
    const std::string raw = b64decode(b64);
    if (raw.empty()) return JS_NewString(ctx, "");
    unsigned char md[16] = {0}; unsigned int mdLen = 0;
    EVP_Digest(reinterpret_cast<const unsigned char*>(raw.data()), raw.size(), md, &mdLen, EVP_md5(), nullptr);
    static const char* hex = "0123456789abcdef";
    std::string name; for (unsigned int i = 0; i < mdLen; ++i) { name += hex[md[i] >> 4]; name += hex[md[i] & 0xF]; }
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec);
    if (ec) return JS_NewString(ctx, "");
    const fs::path path = dir / name;
    { std::ofstream f(path, std::ios::binary); f.write(raw.data(), static_cast<std::streamsize>(raw.size())); }
    return JS_NewString(ctx, image_resources::toFileUri(path).c_str());
}

// ─── G5: seal.applyPlayerGroupCardByTemplate(ctx, tmpl)（对齐海豹 dice_jsvm.go）───
// 模板求值（{变量}/{表达式} 替换，与 seal.format 同款）→ 设置群名片 → 返回文本。
static std::string formatTemplateStr(JSContext* ctx, JSValueConst ctxObj, const std::string& s) {
    auto* m = mgrOf(ctx);
    std::string out; size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '{') {
            size_t end = s.find('}', i);
            if (end != std::string::npos) {
                std::string inner = s.substr(i + 1, end - i - 1);
                if (inner.rfind("$t", 0) == 0) out += s.substr(i, end - i + 1);   // 临时变量：原样保留
                else if (!inner.empty() && inner[0] == '$') out += (m ? m->kvGet(varKeyOf(ctx, ctxObj, inner)) : "");
                else if (m) out += m->evalDice(inner);
                else out += inner;
                i = end + 1; continue;
            }
        }
        out += s[i++];
    }
    return out;
}
static JSValue jsApplyPlayerGroupCardByTemplate(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 1) return JS_NewString(ctx, "");
    std::string tmpl;
    if (argc >= 2 && JS_IsString(argv[1])) tmpl = toStr(ctx, argv[1]);
    if (tmpl.empty() || tmpl == "undefined") {   // 海豹：无模板时用 player.autoSetNameTemplate
        JSValue p = JS_GetPropertyStr(ctx, argv[0], "player");
        if (JS_IsObject(p)) tmpl = getStrProp(ctx, p, "autoSetNameTemplate");
        JS_FreeValue(ctx, p);
    }
    if (tmpl.empty() || tmpl == "undefined") return JS_NewString(ctx, "");
    const std::string text = formatTemplateStr(ctx, argv[0], tmpl);
    m->groupAdmin(ctxStr(ctx, argv[0], "endPoint", "id"), transportOf(ctx, argv[0]), "card",
                  publicTarget(ctx, argv[0], ctxStr(ctx, argv[0], "group", "groupId"), true),
                  publicTarget(ctx, argv[0], ctxStr(ctx, argv[0], "player", "userId"), false), 0, text);
    return JS_NewString(ctx, text.c_str());
}

// ─── G1: CommonJS require（对齐海豹 goja_nodejs/require 的按名解析）───
// 解析 <pluginDir>/<name>.js、<name>/index.js、<name>/<name>.js，包装执行并缓存 exports。
static JSValue jsRequire(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 1) return JS_NewString(ctx, "");
    const std::string name = toStr(ctx, argv[0]);
    if (name.empty()) return JS_ThrowTypeError(ctx, "require: empty module name");
    std::string dir = m->pluginDir(); if (dir.empty()) dir = "data/plugins/js";
    std::error_code ec;
    fs::path resolved;
    for (const auto& c : { fs::path(dir) / (name + ".js"), fs::path(dir) / name / "index.js",
                           fs::path(dir) / name / (name + ".js") })
        if (fs::is_regular_file(c, ec)) { resolved = c; break; }
    if (resolved.empty()) return JS_ThrowTypeError(ctx, "Cannot find module '%s'", name.c_str());
    if (fs::file_size(resolved, ec) > 4 * 1024 * 1024 || ec)
        return JS_ThrowTypeError(ctx, "require: module exceeds 4 MiB source limit or cannot be read");
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue cache = JS_GetPropertyStr(ctx, g, "__requireCache");
    if (!JS_IsObject(cache)) { cache = JS_NewObject(ctx); JS_SetPropertyStr(ctx, g, "__requireCache", JS_DupValue(ctx, cache)); }
    const std::string key = dnx_u8str(resolved);
    JSValue cached = JS_GetPropertyStr(ctx, cache, key.c_str());
    if (!JS_IsUndefined(cached)) { JS_FreeValue(ctx, g); JS_FreeValue(ctx, cache); return cached; }
    JS_FreeValue(ctx, cached);
    std::string src;
    { std::ifstream f(resolved, std::ios::binary); src.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>()); }
    const std::string wrapped = "(function(module,exports,require,__dirname){\n" + src + "\n})";
    JSValue fn = JS_Eval(ctx, wrapped.c_str(), wrapped.size(), ("<require:" + name + ">").c_str(), JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(fn)) { JS_FreeValue(ctx, g); JS_FreeValue(ctx, cache); return JS_EXCEPTION; }
    JSValue moduleObj = JS_NewObject(ctx);
    JSValue exportsObj = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, moduleObj, "exports", JS_DupValue(ctx, exportsObj));
    JSValue requireFn = JS_GetPropertyStr(ctx, g, "require");
    JSValue dirnameV = JS_NewString(ctx, dnx_u8str(resolved.parent_path()).c_str());
    JSValue args[4] = { moduleObj, exportsObj, requireFn, dirnameV };
    JSValue ret = JS_Call(ctx, fn, JS_UNDEFINED, 4, args);
    JS_FreeValue(ctx, fn); JS_FreeValue(ctx, exportsObj); JS_FreeValue(ctx, dirnameV); JS_FreeValue(ctx, requireFn);
    if (JS_IsException(ret)) { JS_FreeValue(ctx, moduleObj); JS_FreeValue(ctx, g); JS_FreeValue(ctx, cache); return JS_EXCEPTION; }
    JS_FreeValue(ctx, ret);
    JSValue moduleExports = JS_GetPropertyStr(ctx, moduleObj, "exports");
    JS_SetPropertyStr(ctx, cache, key.c_str(), JS_DupValue(ctx, moduleExports));
    JS_FreeValue(ctx, moduleObj);
    JS_FreeValue(ctx, g); JS_FreeValue(ctx, cache);
    return moduleExports;
}
// ─── G4: .ts → JS（优先 esbuild 子进程；不可用时回退简易类型剥离）───
static std::string jsTsToJs(const std::string& src, const std::string& file) {
    // 1) esbuild（对齐海豹 esbuild Transform）：需 esbuild 在 PATH 或 data/esbuild/。
    {
        std::error_code ec;
        const std::string tag = std::to_string((long long)std::time(nullptr)) + "_" + std::to_string((long long)(uintptr_t)&src);
        const fs::path tmpDir = fs::temp_directory_path(ec);
        const fs::path tmpTs = tmpDir / ("dn_ts_" + tag + ".ts");
        const fs::path tmpJs = tmpDir / ("dn_ts_" + tag + ".js");
        if (!ec) {
            { std::ofstream f(tmpTs, std::ios::binary); f << src; }
            // Capturing the output replaces the >nul / >/dev/null tail, which
            // was the only reason this needed a shell.
            dice::proc::runPathsCancellable("esbuild",
                                 {tmpTs, "--loader=ts", "--format=cjs",
                                  "--outfile=" + tmpJs.string()},
                                 [] { return ScriptExecution::expired(); }, 4096, true);
            std::string out;
            if (fs::is_regular_file(tmpJs, ec)) {
                std::ifstream f(tmpJs, std::ios::binary);
                out.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            }
            fs::remove(tmpTs, ec); fs::remove(tmpJs, ec);
            if (!out.empty()) return out;
        }
        DICE_LOG_WARN("[js] {}: esbuild 不可用，使用简易 TS 剥离（复杂类型语法可能失败）", file);
    }
    // 2) 简易剥离：常见 TS 语法（interface/type/enum 块、import type、as、参数/返回/变量注解、非空断言）。
    std::string out;
    std::istringstream ss(src); std::string line;
    bool inBlock = false;
    auto stripLine = [](std::string s) {
        s = std::regex_replace(s, std::regex(R"(\s+as\s+[A-Za-z_$][\w.$\[\]<>]*(?=\s*[,;)}\]]))"), "");
        s = std::regex_replace(s, std::regex(R"(\b(let|const|var)\s+([A-Za-z_$][\w$]*)\s*:\s*[^=;]+(?==))"), " $1 $2");
        s = std::regex_replace(s, std::regex(R"(\)\s*:\s*[A-Za-z_$][\w.<>\[\],|&{}() ]*(?=\s*\{))"), ")");
        s = std::regex_replace(s, std::regex(R"(\(\s*([A-Za-z_$][\w$]*)\s*:\s*[^,)]+)"), "($1");
        s = std::regex_replace(s, std::regex(R"(\b([A-Za-z_$][\w$]*)\s*!\s*(?=[.,;)\]}]))"), " $1");
        return s;
    };
    while (std::getline(ss, line)) {
        std::string t = line; size_t b = t.find_first_not_of(" \t"); if (b != std::string::npos) t = t.substr(b);
        if (inBlock) { if (t == "}") inBlock = false; continue; }
        if (t.rfind("interface ", 0) == 0 || t.rfind("type ", 0) == 0 || t.rfind("enum ", 0) == 0) { inBlock = true; continue; }
        if (t.rfind("import type", 0) == 0) continue;
        if (t.rfind("export type", 0) == 0) continue;
        out += stripLine(line); out += '\n';
    }
    return out;
}
// ─── base64 (atob / btoa) ────────────────────────────────────
static const char* kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static std::string b64encode(const std::string& in) {
    std::string out; int val = 0, bits = -6;
    for (unsigned char c : in) { val = (val << 8) + c; bits += 8;
        while (bits >= 0) { out.push_back(kB64[(val >> bits) & 0x3F]); bits -= 6; } }
    if (bits > -6) out.push_back(kB64[((val << 8) >> (bits + 8)) & 0x3F]);
    while (out.size() % 4) out.push_back('=');
    return out;
}
static std::string b64decode(const std::string& in) {
    std::vector<int> T(256, -1);
    for (int i = 0; i < 64; ++i) T[(unsigned char)kB64[i]] = i;
    std::string out; int val = 0, bits = -8;
    for (unsigned char c : in) { if (T[c] == -1) break; val = (val << 6) + T[c]; bits += 6;
        if (bits >= 0) { out.push_back(char((val >> bits) & 0xFF)); bits -= 8; } }
    return out;
}
static JSValue jsBtoa(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    return JS_NewString(ctx, b64encode(argc > 0 ? toStr(ctx, argv[0]) : "").c_str());
}
static JSValue jsAtob(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    std::string s = argc > 0 ? toStr(ctx, argv[0]) : "";
    // 海豹语义：先剥离 data:*;base64, 前缀（dice_jsvm.go atob）。
    if (auto p = s.find(";base64,"); p != std::string::npos && s.rfind("data:", 0) == 0) s = s.substr(p + 8);
    return JS_NewString(ctx, b64decode(s).c_str());
}
static JSValue jsGetVersion(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "version", JS_NewString(ctx, "Dice!Next-3.0"));
    JS_SetPropertyStr(ctx, o, "versionSimple", JS_NewString(ctx, "3.0.0"));
    JS_SetPropertyStr(ctx, o, "versionCode", JS_NewInt32(ctx, 30000));
    JSValue d = JS_NewObject(ctx);   // 海豹 versionDetail{major,minor,patch}
    JS_SetPropertyStr(ctx, d, "major", JS_NewInt32(ctx, 3));
    JS_SetPropertyStr(ctx, d, "minor", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, d, "patch", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, o, "versionDetail", d);
    return o;
}

// ─── seal.vars / setVar* / format（持久化 KV，按 $m/$g/$ 作用域）────
static std::string varKeyOf(JSContext* ctx, JSValueConst ctxObj, const std::string& name) {
    std::string n = name, scope = "G";
    if (n.rfind("$m", 0) == 0)      { scope = "m"; n = n.substr(2); }
    else if (n.rfind("$g", 0) == 0) { scope = "g"; n = n.substr(2); }
    else if (n.rfind("$", 0) == 0)  { scope = "G"; n = n.substr(1); }
    std::string uid, gid;
    JSValue player = JS_GetPropertyStr(ctx, ctxObj, "player"); uid = getStrProp(ctx, player, "userId"); JS_FreeValue(ctx, player);
    JSValue group  = JS_GetPropertyStr(ctx, ctxObj, "group");  gid = getStrProp(ctx, group, "groupId"); JS_FreeValue(ctx, group);
    if (scope == "m") return "u:" + publicTarget(ctx, ctxObj, uid, false) + ":" + n;
    if (scope == "g") return "g:" + publicTarget(ctx, ctxObj, gid, true) + ":" + n;
    return "G:" + n;
}
static JSValue pairVal(JSContext* ctx, JSValue v, bool ok) {
    JSValue a = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, a, 0, v);
    JS_SetPropertyUint32(ctx, a, 1, JS_NewBool(ctx, ok));
    return a;
}
// 从 ctx 取 platform / userId / groupId（人物卡桥接用）。
static void ctxIds(JSContext* ctx, JSValueConst ctxObj, std::string& plat, std::string& uid, std::string& gid) {
    JSValue player = JS_GetPropertyStr(ctx, ctxObj, "player"); uid = getStrProp(ctx, player, "userId"); JS_FreeValue(ctx, player);
    JSValue group  = JS_GetPropertyStr(ctx, ctxObj, "group");  gid = getStrProp(ctx, group, "groupId"); JS_FreeValue(ctx, group);
    plat = transportOf(ctx, ctxObj);
    uid = publicTarget(ctx, ctxObj, uid, false);
    gid = publicTarget(ctx, ctxObj, gid, true);
}

// seal.favor：直接调用内置好感度系统。ctx 决定平台，userId 省略时为 ctx.player.userId。
static bool favorIds(JSContext* ctx, JSValueConst ctxObj, int argc, JSValueConst* argv,
                     int userArg, std::string& platform, std::string& uid) {
    std::string gid;
    ctxIds(ctx, ctxObj, platform, uid, gid);
    if (argc > userArg && !JS_IsUndefined(argv[userArg]) && !JS_IsNull(argv[userArg]))
        uid = publicTarget(ctx, ctxObj, toStr(ctx, argv[userArg]), false);
    return !platform.empty() && !uid.empty();
}
static JSValue jsFavorGet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); std::string platform, uid;
    if (!m || !m->hasFavorBridge() || argc < 1 || !favorIds(ctx, argv[0], argc, argv, 1, platform, uid))
        return JS_NULL;
    return JS_NewInt32(ctx, m->favorGet(platform, uid));
}
static JSValue jsFavorSet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); std::string platform, uid; int32_t value = 0;
    if (!m || !m->hasFavorBridge() || argc < 2 || JS_ToInt32(ctx, &value, argv[1]) < 0
        || !favorIds(ctx, argv[0], argc, argv, 2, platform, uid)) return JS_NULL;
    return JS_NewInt32(ctx, m->favorSet(platform, uid, value));
}
static JSValue jsFavorAdd(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); std::string platform, uid; int32_t delta = 0;
    if (!m || !m->hasFavorBridge() || argc < 2 || JS_ToInt32(ctx, &delta, argv[1]) < 0
        || !favorIds(ctx, argv[0], argc, argv, 2, platform, uid)) return JS_NULL;
    return JS_NewInt32(ctx, m->favorAdd(platform, uid, delta));
}
static JSValue jsFavorGrow(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); std::string platform, uid;
    if (!m || !m->hasFavorBridge() || argc < 1 || !favorIds(ctx, argv[0], argc, argv, 1, platform, uid))
        return JS_NULL;
    const auto [delta, value] = m->favorGrow(platform, uid);
    JSValue out = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, out, "success", JS_NewBool(ctx, delta >= 0));
    JS_SetPropertyStr(ctx, out, "delta", JS_NewInt32(ctx, delta >= 0 ? delta : 0));
    JS_SetPropertyStr(ctx, out, "value", JS_NewInt32(ctx, value));
    return out;
}
// 「无 $ 前缀」= 人物卡属性（海豹语义）；有 $ = 个人/群/全局/临时变量（走 KV）。
static bool isCardAttrName(const std::string& name) { return !name.empty() && name[0] != '$'; }

// $t 变量同时放在本次消息的上下文里，seal.format 与 vars 的读取才看得到同一个值。
static void setTempVar(JSContext* ctx, JSValueConst ctxObj, const std::string& name, JSValue value) {
    JSValue vars = name.rfind("$t", 0) == 0 && JS_IsObject(ctxObj) ? JS_GetPropertyStr(ctx, ctxObj, "_tempVars") : JS_UNDEFINED;
    if (JS_IsObject(vars)) JS_SetPropertyStr(ctx, vars, name.c_str(), value);
    else JS_FreeValue(ctx, value);
    JS_FreeValue(ctx, vars);
}
static std::optional<std::string> tempVar(JSContext* ctx, JSValueConst ctxObj, const std::string& name) {
    if (name.rfind("$t", 0) != 0 || !JS_IsObject(ctxObj)) return std::nullopt;
    JSValue vars = JS_GetPropertyStr(ctx, ctxObj, "_tempVars");
    JSValue value = JS_IsObject(vars) ? JS_GetPropertyStr(ctx, vars, name.c_str()) : JS_UNDEFINED;
    std::optional<std::string> out;
    if (!JS_IsUndefined(value) && !JS_IsNull(value)) out = toStr(ctx, value);
    JS_FreeValue(ctx, value); JS_FreeValue(ctx, vars);
    return out;
}

static JSValue jsVarIntGet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return pairVal(ctx, JS_NewInt32(ctx, 0), false);
    std::string name = toStr(ctx, argv[1]);
    if (isCardAttrName(name) && m->hasCardBridge()) {   // 桥接到人物卡
        std::string plat, uid, gid; ctxIds(ctx, argv[0], plat, uid, gid);
        long long out = 0;
        bool ok = m->cardGet(plat, uid, gid, name, out);
        return pairVal(ctx, JS_NewInt64(ctx, out), ok);
    }
    std::string raw = tempVar(ctx, argv[0], name).value_or("");
    if (raw.empty()) raw = m->kvGet(varKeyOf(ctx, argv[0], name));
    try { return pairVal(ctx, JS_NewInt64(ctx, std::stoll(raw)), !raw.empty()); }
    catch (...) { return pairVal(ctx, JS_NewInt32(ctx, 0), false); }
}
static JSValue jsVarStrGet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return pairVal(ctx, JS_NewString(ctx, ""), false);
    std::string name = toStr(ctx, argv[1]);
    // 常用临时变量：$t玩家 / $t玩家_RAW 即玩家昵称（海豹内置），让插件回复带上名字。
    if (name == "$t\xe7\x8e\xa9\xe5\xae\xb6" || name == "$t\xe7\x8e\xa9\xe5\xae\xb6_RAW") {  // $t玩家 / $t玩家_RAW
        JSValue player = JS_GetPropertyStr(ctx, argv[0], "player");
        std::string nick = getStrProp(ctx, player, "name"); JS_FreeValue(ctx, player);
        return pairVal(ctx, JS_NewString(ctx, nick.c_str()), !nick.empty());
    }
    // 无 $ 前缀名先看人物卡的「关联/表达式属性」(.st 物防='dex+1')，让海豹规则
    // 插件 strGet 读到原文表达式（如最终物语据此联动算物防）；没有再走 KV。
    if (isCardAttrName(name) && m->hasCardStrBridge()) {
        std::string plat, uid, gid; ctxIds(ctx, argv[0], plat, uid, gid);
        std::string sv;
        if (m->cardGetStr(plat, uid, gid, name, sv))
            return pairVal(ctx, JS_NewString(ctx, sv.c_str()), true);
    }
    if (auto temp = tempVar(ctx, argv[0], name)) return pairVal(ctx, JS_NewString(ctx, temp->c_str()), true);
    std::string key = varKeyOf(ctx, argv[0], name);
    std::string raw = m->kvGet(key, "\x01");
    bool ok = raw != "\x01"; if (!ok) raw = "";
    return pairVal(ctx, JS_NewString(ctx, raw.c_str()), ok);
}
static JSValue jsVarIntSet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (m && argc >= 3) {
        int64_t v = 0; JS_ToInt64(ctx, &v, argv[2]);
        std::string name = toStr(ctx, argv[1]);
        if (isCardAttrName(name) && m->hasCardBridge()) {   // 桥接到人物卡
            std::string plat, uid, gid; ctxIds(ctx, argv[0], plat, uid, gid);
            m->cardSet(plat, uid, gid, name, v);
        } else {
            m->kvSet(varKeyOf(ctx, argv[0], name), std::to_string(v));
            setTempVar(ctx, argv[0], name, JS_NewInt64(ctx, v));
        }
    }
    return JS_UNDEFINED;
}
static JSValue jsVarStrSet(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (m && argc >= 3) {
        const auto name = toStr(ctx, argv[1]), value = toStr(ctx, argv[2]);
        m->kvSet(varKeyOf(ctx, argv[0], name), value);
        setTempVar(ctx, argv[0], name, JS_NewString(ctx, value.c_str()));
    }
    return JS_UNDEFINED;
}

/// 整段按 DiceScript 求值；模板里没有需要它的写法、或求值失败时返回空。
static std::optional<std::string> scriptFormatted(JSContext* ctx, JSValueConst ctxObj, const std::string& text) {
    auto* m = mgrOf(ctx);
    if (!m || !JS_IsObject(ctxObj)) return std::nullopt;
    Message message;
    ctxIds(ctx, ctxObj, message.platform, message.senderId, message.targetId);
    if (message.platform.empty() || message.senderId.empty()) return std::nullopt;
    message.adapterId = ctxStr(ctx, ctxObj, "endPoint", "id");
    JSValue flag = JS_GetPropertyStr(ctx, ctxObj, "isPrivate");
    const bool isPrivate = JS_ToBool(ctx, flag) > 0; JS_FreeValue(ctx, flag);
    message.type = isPrivate || message.targetId.empty() ? MessageType::kPrivate : MessageType::kGroup;
    if (message.type == MessageType::kPrivate) message.targetId = message.senderId;
    std::map<std::string, std::string> temps, stored;
    JSValue vars = JS_GetPropertyStr(ctx, ctxObj, "_tempVars");
    JSPropertyEnum* names = nullptr; uint32_t count = 0;
    if (JS_IsObject(vars) && JS_GetOwnPropertyNames(ctx, &names, &count, vars, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
        for (uint32_t i = 0; i < count; ++i) {
            const char* name = JS_AtomToCString(ctx, names[i].atom);
            JSValue value = JS_GetProperty(ctx, vars, names[i].atom);
            if (name) {
                const auto shown = toStr(ctx, value);
                temps[name] = JS_IsNumber(value) && shown.find_first_not_of("-0123456789") == std::string::npos
                    ? "{\"t\":0,\"v\":" + shown + "}"
                    : nlohmann::json{{"t", 2}, {"v", shown}}.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                JS_FreeCString(ctx, name);
            }
            JS_FreeValue(ctx, value); JS_FreeAtom(ctx, names[i].atom);
        }
        js_free(ctx, names);
    }
    JS_FreeValue(ctx, vars);
    auto out = m->scriptFormat(message, text, temps, stored);
    if (out) for (const auto& [name, encoded] : stored) {
        const auto value = nlohmann::json::parse(encoded, nullptr, false);
        if (!value.is_object() || !value.contains("v")) continue;
        if (value["v"].is_number_integer()) setTempVar(ctx, ctxObj, name, JS_NewInt64(ctx, value["v"].get<int64_t>()));
        else if (value["v"].is_string()) setTempVar(ctx, ctxObj, name, JS_NewString(ctx, value["v"].get<std::string>().c_str()));
    }
    return out;
}
static JSValue jsFormat(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc < 2) return JS_NewString(ctx, "");
    JSValueConst ctxObj = argv[0];
    std::string s = toStr(ctx, argv[1]);
    auto* m = mgrOf(ctx);
    if (auto script = scriptFormatted(ctx, ctxObj, s)) return JS_NewString(ctx, script->c_str());
    std::string out; size_t i = 0;
    while (i < s.size()) {
        if (s[i] == '{') {
            size_t end = s.find('}', i);
            if (end != std::string::npos) {
                std::string inner = s.substr(i + 1, end - i - 1);
                if (inner.rfind("$t", 0) == 0) {
                    JSValue vars = JS_GetPropertyStr(ctx, ctxObj, "_tempVars");
                    JSValue value = JS_IsObject(vars)
                        ? JS_GetPropertyStr(ctx, vars, inner.c_str()) : JS_UNDEFINED;
                    if (!JS_IsUndefined(value) && !JS_IsNull(value))
                        out += toStr(ctx, value);
                    else
                        out += s.substr(i, end - i + 1);   // 未知临时变量保持可见，便于插件诊断
                    JS_FreeValue(ctx, value);
                    JS_FreeValue(ctx, vars);
                }
                else if (!inner.empty() && inner[0] == '$') out += (m ? m->kvGet(varKeyOf(ctx, ctxObj, inner)) : "");  // 个人/群/全局变量
                else if (m) out += m->evalDice(inner);                              // 表达式：交骰子引擎求值
                else out += inner;
                i = end + 1; continue;
            }
        }
        out += s[i++];
    }
    return JS_NewString(ctx, out.c_str());
}

// ─── ext.storage / 配置项（用持久化 KV，按 ext.name 命名空间）──────
static std::string extStorageKey(JSContext* ctx, JSValueConst extObj, const std::string& key) {
    return "ext:" + getStrProp(ctx, extObj, "name") + ":" + key;
}
static JSValue jsStorageSet(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (m && argc >= 2) m->kvSet(extStorageKey(ctx, this_val, toStr(ctx, argv[0])), toStr(ctx, argv[1]));
    return JS_UNDEFINED;
}
static JSValue jsStorageGet(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 1) return JS_NewString(ctx, "");
    return JS_NewString(ctx, m->kvGet(extStorageKey(ctx, this_val, toStr(ctx, argv[0]))).c_str());
}

// ─── 配置项 register*Config / get*Config（kv 持久化，cfg:<ext>:<key>）────
static std::string cfgKey(JSContext* ctx, JSValueConst extObj, const std::string& key) {
    return "cfg:" + getStrProp(ctx, extObj, "name") + ":" + key;
}
static std::string jsArrToJson(JSContext* ctx, JSValueConst arr) {
    json j = json::array();
    uint32_t len = 0; JSValue l = JS_GetPropertyStr(ctx, arr, "length"); JS_ToUint32(ctx, &len, l); JS_FreeValue(ctx, l);
    for (uint32_t i = 0; i < len; ++i) { JSValue v = JS_GetPropertyUint32(ctx, arr, i); j.push_back(toStr(ctx, v)); JS_FreeValue(ctx, v); }
    return j.dump();
}
static JSValue jsonToArr(JSContext* ctx, const std::string& s) {
    JSValue a = JS_NewArray(ctx);
    try { json j = json::parse(s); if (j.is_array()) { uint32_t i = 0;
        for (auto& e : j) JS_SetPropertyUint32(ctx, a, i++, JS_NewString(ctx, e.is_string() ? e.get<std::string>().c_str() : e.dump().c_str())); } }
    catch (...) {}
    return a;
}
// 若该 key 尚无值则写入默认值。
static void cfgDefault(JsPluginManager* m, const std::string& k, const std::string& def) {
    if (m->kvGet(k, "\x01") == "\x01") m->kvSet(k, def);
}
// 注册一个配置项：写默认值（若无） + 记录元数据（供 WebUI 渲染输入框）。
// SealDice 调用约定：register*Config(ext, key, default, [description])；
// option 为 register*Config(ext, key, default, optionsArray, [description])。
static void regCfg(JSContext* ctx, int argc, JSValueConst* argv,
                   const char* type, const std::string& def, const std::string& optionsJson = "") {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return;
    std::string ext = getStrProp(ctx, argv[0], "name");
    std::string key = toStr(ctx, argv[1]);
    int descIdx = (std::string(type) == "option") ? 4 : 3;
    std::string desc = (argc > descIdx && JS_IsString(argv[descIdx])) ? toStr(ctx, argv[descIdx]) : "";
    cfgDefault(m, "cfg:" + ext + ":" + key, def);
    m->addConfig(ext, key, type, def, desc, optionsJson);
}
static JSValue jsRegStrCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc >= 3) regCfg(ctx, argc, argv, "string", toStr(ctx, argv[2]));
    return JS_UNDEFINED;
}
static JSValue jsRegIntCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc >= 3) regCfg(ctx, argc, argv, "int", toStr(ctx, argv[2]));
    return JS_UNDEFINED;
}
static JSValue jsRegFloatCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc >= 3) regCfg(ctx, argc, argv, "float", toStr(ctx, argv[2]));
    return JS_UNDEFINED;
}
static JSValue jsRegBoolCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc >= 3) regCfg(ctx, argc, argv, "bool", JS_ToBool(ctx, argv[2]) ? "1" : "0");
    return JS_UNDEFINED;
}
static JSValue jsRegTmplCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc >= 3) regCfg(ctx, argc, argv, "template", jsArrToJson(ctx, argv[2]));
    return JS_UNDEFINED;
}
static JSValue jsRegOptCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    if (argc >= 3) regCfg(ctx, argc, argv, "option", toStr(ctx, argv[2]),
                          argc >= 4 ? jsArrToJson(ctx, argv[3]) : std::string());
    return JS_UNDEFINED;
}
static JSValue jsGetStrCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return JS_NewString(ctx, "");
    return JS_NewString(ctx, m->kvGet(cfgKey(ctx, argv[0], toStr(ctx, argv[1]))).c_str());
}
static JSValue jsGetIntCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return JS_NewInt32(ctx, 0);
    try { return JS_NewInt64(ctx, std::stoll(m->kvGet(cfgKey(ctx, argv[0], toStr(ctx, argv[1])), "0"))); } catch (...) { return JS_NewInt32(ctx, 0); }
}
static JSValue jsGetFloatCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return JS_NewFloat64(ctx, 0);
    try { return JS_NewFloat64(ctx, std::stod(m->kvGet(cfgKey(ctx, argv[0], toStr(ctx, argv[1])), "0"))); } catch (...) { return JS_NewFloat64(ctx, 0); }
}
static JSValue jsGetBoolCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return JS_NewBool(ctx, 0);
    return JS_NewBool(ctx, m->kvGet(cfgKey(ctx, argv[0], toStr(ctx, argv[1]))) == "1");
}
static JSValue jsGetTmplCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return JS_NewArray(ctx);
    return jsonToArr(ctx, m->kvGet(cfgKey(ctx, argv[0], toStr(ctx, argv[1])), "[]"));
}
static JSValue jsGetOptCfg(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) { return jsGetStrCfg(ctx, JS_UNDEFINED, argc, argv); }
// newConfigItem(key, default[, desc]) / newConfigItem(ext, key, default[, desc])
// → 海豹 ConfigItem 对象，供随后 registerConfig(ext, ...items) 批量注册。
static JSValue jsNewConfigItem(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    int i = (argc > 0 && JS_IsObject(argv[0]) && !JS_IsArray(argv[0])) ? 1 : 0;   // 跳过可选的 ext 参数
    JSValue item = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, item, "key", JS_NewString(ctx, (argc > i) ? toStr(ctx, argv[i]).c_str() : ""));
    if (argc > i + 1) {
        JSValueConst dv = argv[i + 1];
        JS_SetPropertyStr(ctx, item, "defaultValue", JS_DupValue(ctx, dv));
        JS_SetPropertyStr(ctx, item, "value",        JS_DupValue(ctx, dv));
        const char* type = "string";
        if (JS_IsBool(dv)) type = "bool";
        else if (JS_IsNumber(dv)) { double d = 0; JS_ToFloat64(ctx, &d, dv); type = (d == (double)(long long)d) ? "int" : "float"; }
        else if (JS_IsArray(dv)) type = "template";
        JS_SetPropertyStr(ctx, item, "type", JS_NewString(ctx, type));
    }
    if (argc > i + 2 && JS_IsString(argv[i + 2])) JS_SetPropertyStr(ctx, item, "description", JS_DupValue(ctx, argv[i + 2]));
    return item;
}
static JSValue jsRegisterConfig(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return JS_UNDEFINED;
    std::string ext = getStrProp(ctx, argv[0], "name");
    for (int i = 1; i < argc; ++i) {
        if (!JS_IsObject(argv[i])) continue;
        std::string key = getStrProp(ctx, argv[i], "key");
        if (key.empty()) continue;
        std::string type = getStrProp(ctx, argv[i], "type"); if (type.empty()) type = "string";
        JSValue dv = JS_GetPropertyStr(ctx, argv[i], "defaultValue");
        if (JS_IsUndefined(dv)) { JS_FreeValue(ctx, dv); dv = JS_GetPropertyStr(ctx, argv[i], "value"); }
        std::string def = (type == "template" && JS_IsArray(dv)) ? jsArrToJson(ctx, dv) : toStr(ctx, dv);
        JS_FreeValue(ctx, dv);
        std::string desc = getStrProp(ctx, argv[i], "description");
        cfgDefault(m, "cfg:" + ext + ":" + key, def);
        m->addConfig(ext, key, type, def, desc, "");
    }
    return JS_UNDEFINED;
}
// 海豹 getConfig 返回 ConfigItem 对象（插件常读 .value）；保留 value 为字符串兼容旧读法。
static JSValue jsGetConfig(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m || argc < 2) return JS_NewObject(ctx);
    std::string key = toStr(ctx, argv[1]);
    std::string val = m->kvGet(cfgKey(ctx, argv[0], key));
    JSValue o = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, o, "key",   JS_NewString(ctx, key.c_str()));
    JS_SetPropertyStr(ctx, o, "value", JS_NewString(ctx, val.c_str()));
    return o;
}

// ─── seal.deck.draw → 海豹返回对象 {exists,err,result} ────────
static JSValue jsDeckDraw(JSContext* ctx, JSValueConst, int argc, JSValueConst* argv) {
    JSValue o = JS_NewObject(ctx);
    auto* m = mgrOf(ctx);
    std::string result;
    if (m && argc >= 2) result = m->drawDeck(toStr(ctx, argv[1]), argc >= 3 ? JS_ToBool(ctx, argv[2]) : false);
    JS_SetPropertyStr(ctx, o, "exists", JS_NewBool(ctx, !result.empty()));
    JS_SetPropertyStr(ctx, o, "err",    JS_NewString(ctx, ""));
    JS_SetPropertyStr(ctx, o, "result", JS_NewString(ctx, result.c_str()));
    return o;
}
// seal.getEndPoints() → 当前所有适配器的 SealDice EndPointInfoBase 快照。
static JSValue jsGetEndPoints(JSContext* ctx, JSValueConst, int, JSValueConst*) {
    JSValue array = JS_NewArray(ctx);
    auto* manager = mgrOf(ctx);
    if (!manager) return array;
    const auto endpoints = manager->endpointInfos();
    for (uint32_t i = 0; i < endpoints.size(); ++i) {
        const auto& endpoint = endpoints[i];
        JSValue value = JS_NewObject(ctx);
        JS_SetPropertyStr(ctx, value, "id", JS_NewString(ctx, endpoint.id.c_str()));
        JS_SetPropertyStr(ctx, value, "nickname", JS_NewString(ctx, endpoint.nickname.c_str()));
        JS_SetPropertyStr(ctx, value, "state", JS_NewInt32(ctx, endpoint.state));
        JS_SetPropertyStr(ctx, value, "userId", JS_NewString(ctx, endpoint.userId.c_str()));
        JS_SetPropertyStr(ctx, value, "groupNum", JS_NewInt64(ctx, endpoint.groupNum));
        JS_SetPropertyStr(ctx, value, "cmdExecutedNum", JS_NewInt64(ctx, endpoint.cmdExecutedNum));
        JS_SetPropertyStr(ctx, value, "cmdExecutedLastTime", JS_NewInt64(ctx, endpoint.cmdExecutedLastTime));
        JS_SetPropertyStr(ctx, value, "onlineTotalTime", JS_NewInt64(ctx, endpoint.onlineTotalTime));
        JS_SetPropertyStr(ctx, value, "platform", JS_NewString(ctx, endpoint.platform.c_str()));
        JS_SetPropertyStr(ctx, value, "enable", JS_NewBool(ctx, endpoint.enable));
        JS_SetPropertyStr(ctx, value, "_transport", JS_NewString(ctx, endpoint.transport.c_str()));
        JS_SetPropertyStr(ctx, value, "_bot", JS_NewString(ctx, endpoint.bot.c_str()));
        JS_SetPropertyStr(ctx, value, "protocolType", JS_NewString(ctx, endpoint.protocolType.c_str()));
        JS_SetPropertyUint32(ctx, array, i, value);
    }
    return array;
}

// ─── JsPluginManager ─────────────────────────────────────────

// ─── G2: WebSocket（drogon 客户端；事件回调经 scheduler 投递到 drogon loop）───
static std::mutex sWsMutex;
static std::map<int64_t, drogon::WebSocketClientPtr> sWsConns;

void JsPluginManager::wsConnect(JSContext* ctx, JSValue obj, const std::string& url) {
    std::lock_guard<ScriptMutex> lk(mutex_);
    if (!ctx_) return;
    const int64_t id = ++wsSeq_;
    wsObjs_[id] = JS_DupValue(ctx, obj);
    wsContexts_[id] = loggingContextForCall();
    JS_SetPropertyStr(ctx, obj, "__wsId", JS_NewInt64(ctx, id));
    JS_SetPropertyStr(ctx, obj, "readyState", JS_NewInt32(ctx, 0));
    if (!scheduler_) return;
    scheduler_(0.0, [this, id, url] {
        try {
            std::lock_guard<ScriptMutex> lock(mutex_);
            if (!ctx_ || !wsObjs_.count(id)) return; // reload may precede the queued connect
            auto client = drogon::WebSocketClient::newWebSocketClient(url);
            client->setMessageHandler([schedule = scheduler_, this, id](std::string&& msg, const drogon::WebSocketClientPtr&, const drogon::WebSocketMessageType&) {
                if (schedule) schedule(0, [this, id, data = std::move(msg)] { wsFire(id, "message", data); });
            });
            client->setConnectionClosedHandler([schedule = scheduler_, this, id](const drogon::WebSocketClientPtr&) {
                if (schedule) schedule(0, [this, id] { wsFire(id, "close", ""); });
            });
            auto req = drogon::HttpRequest::newHttpRequest();
            req->setPath("/");
            client->connectToServer(req, [schedule = scheduler_, this, id](drogon::ReqResult r, const drogon::HttpResponsePtr&, const drogon::WebSocketClientPtr&) {
                if (schedule) schedule(0, [this, id, r] {
                    if (r == drogon::ReqResult::Ok) wsFire(id, "open", "");
                    else wsFire(id, "error", "connect failed");
                });
            });
            { std::lock_guard<std::mutex> lk2(sWsMutex); sWsConns[id] = client; }
        } catch (const ScriptBusy& busy) { if (!busy.nested()) throw; wsFire(id, "error", busy.what()); }   // 尚未开始执行：稍后重试
        catch (const std::exception& e) { wsFire(id, "error", e.what()); }
    });
}

void JsPluginManager::wsFire(int64_t id, const char* evt, const std::string& data) {
    std::lock_guard<ScriptMutex> lk(mutex_);
    DirectoryRefresh refresh{*this};
    if (!ctx_) return;
    auto it = wsObjs_.find(id);
    if (it == wsObjs_.end()) return;
    auto context = wsContexts_[id];
    context.trigger = "插件 WebSocket 回调：" + std::string(evt);
    ProcessingScope logScope(std::move(context));
    JS_UpdateStackTop(rt_);
    JSValue obj = it->second;
    const std::string ev = evt;
    if (ev == "open") JS_SetPropertyStr(ctx_, obj, "readyState", JS_NewInt32(ctx_, 1));
    else if (ev == "close" || ev == "error") JS_SetPropertyStr(ctx_, obj, "readyState", JS_NewInt32(ctx_, 3));
    JSValue cb = JS_GetPropertyStr(ctx_, obj, ("on" + ev).c_str());
    if (JS_IsFunction(ctx_, cb)) {
        JSValue arg = JS_UNDEFINED;
        if (ev == "message") { arg = JS_NewObject(ctx_); JS_SetPropertyStr(ctx_, arg, "data", JS_NewString(ctx_, data.c_str())); }
        JSValue r = JS_Call(ctx_, cb, obj, JS_IsUndefined(arg) ? 0 : 1, &arg);
        if (JS_IsException(r)) { JSValue e = JS_GetException(ctx_); DICE_LOG_ERROR("[js] ws {} error: {}", ev, jsErrorDetails(ctx_, e)); JS_FreeValue(ctx_, e); }
        JS_FreeValue(ctx_, r);
        if (!JS_IsUndefined(arg)) JS_FreeValue(ctx_, arg);
    }
    JS_FreeValue(ctx_, cb);
    drainJobs();
    if (ev == "close") wsContexts_.erase(id);
    if (ev == "close") { JS_FreeValue(ctx_, it->second); wsObjs_.erase(it); { std::lock_guard<std::mutex> lk2(sWsMutex); sWsConns.erase(id); } }
}

void JsPluginManager::wsSend(int64_t id, const std::string& data) {
    if (!scheduler_) return;
    scheduler_(0.0, [this, id, data] {
        std::lock_guard<std::mutex> lk(sWsMutex);
        auto it = sWsConns.find(id); if (it == sWsConns.end()) return;
        if (auto conn = it->second->getConnection()) conn->send(data);
    });
}

void JsPluginManager::wsClose(int64_t id) {
    if (!scheduler_) return;
    scheduler_(0.0, [this, id] {
        std::lock_guard<std::mutex> lk(sWsMutex);
        auto it = sWsConns.find(id); if (it == sWsConns.end()) return;
        if (auto conn = it->second->getConnection()) conn->shutdown();
    });
}

void JsPluginManager::wsCleanup() {
    std::lock_guard<ScriptMutex> lk(mutex_);
    wsCleanupLocked();
}

void JsPluginManager::wsCleanupLocked() {
    for (auto& [id, obj] : wsObjs_) if (ctx_) JS_FreeValue(ctx_, obj);
    wsObjs_.clear();
    wsContexts_.clear();
    { std::lock_guard<std::mutex> lk2(sWsMutex); for (auto& [id, c] : sWsConns) if (c) c->stop(); sWsConns.clear(); }
}

// JS 绑定：new WebSocket(url)；实例方法 send/close。
static JSValue jsWsSendFn(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx); if (!m) return JS_UNDEFINED;
    JSValue p = JS_GetPropertyStr(ctx, this_val, "__wsId");
    int64_t id = 0; if (JS_IsNumber(p)) JS_ToInt64(ctx, &id, p);
    JS_FreeValue(ctx, p);
    m->wsSend(id, argc > 0 ? toStr(ctx, argv[0]) : "");
    return JS_UNDEFINED;
}
static JSValue jsWsCloseFn(JSContext* ctx, JSValueConst this_val, int, JSValueConst*) {
    auto* m = mgrOf(ctx); if (!m) return JS_UNDEFINED;
    JSValue p = JS_GetPropertyStr(ctx, this_val, "__wsId");
    int64_t id = 0; if (JS_IsNumber(p)) JS_ToInt64(ctx, &id, p);
    JS_FreeValue(ctx, p);
    m->wsClose(id);
    return JS_UNDEFINED;
}
static JSValue jsWebSocketCtor(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
    auto* m = mgrOf(ctx);
    if (!m || argc < 1) return JS_ThrowTypeError(ctx, "WebSocket: url required");
    std::string url = toStr(ctx, argv[0]);
    if (url.rfind("ws://", 0) != 0 && url.rfind("wss://", 0) != 0)
        return JS_ThrowTypeError(ctx, "WebSocket: url must start with ws:// or wss://");
    JS_SetPropertyStr(ctx, this_val, "url", JS_NewString(ctx, url.c_str()));
    JS_SetPropertyStr(ctx, this_val, "readyState", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, this_val, "send", JS_NewCFunction(ctx, jsWsSendFn, "send", 1));
    JS_SetPropertyStr(ctx, this_val, "close", JS_NewCFunction(ctx, jsWsCloseFn, "close", 0));
    m->wsConnect(ctx, this_val, url);
    return JS_DupValue(ctx, this_val);
}
JsPluginManager::~JsPluginManager() { freeRuntime(); }

void JsPluginManager::freeRuntime() {
    ++runtimeGeneration_;
    std::atomic_store(&directory_, DirectorySnapshot{});
    if (ctx_) {
        for (auto& e : exts_) JS_FreeValue(ctx_, e.first);
        exts_.clear();
        for (auto& [id, t] : timers_) JS_FreeValue(ctx_, t.cb);   // drop pending timers
        timers_.clear();
        wsCleanupLocked();   // reload already owns mutex_; destructor is single-threaded
        JS_FreeContext(ctx_); ctx_ = nullptr;
    }
    if (rt_) { JS_FreeRuntime(rt_); rt_ = nullptr; }
    {
        std::lock_guard<std::mutex> lk(kvMutex_);
        if (kvDb_) { sqlite3_close(kvDb_); kvDb_ = nullptr; }
    }
}

bool JsPluginManager::init() {
    if (ctx_) return true;
    rt_ = JS_NewRuntime();
    if (!rt_) return false;
    JS_SetMemoryLimit(rt_, memoryLimit_);
    JS_SetMaxStackSize(rt_, 1024 * 1024);
    JS_SetInterruptHandler(rt_, [](JSRuntime*, void*) { return ScriptExecution::expired() ? 1 : 0; }, nullptr);
    ctx_ = JS_NewContext(rt_);
    if (!ctx_) { JS_FreeRuntime(rt_); rt_ = nullptr; return false; }
    JS_SetContextOpaque(ctx_, this);
    installGlobals();
    openKvStore();
    return true;
}

// ─── 持久化 KV：data/plugins.db（表 js_kv）─────────────────────
// 设计：内存 kv_ 作读缓存（命中按完整 key，跨插件共享语义与旧实现一致）；
// 写为单行 upsert（不再整表覆写文件）。ns 列只用于「按插件查看/导出/删除」。
//
// ns 推导：ext:<插件>:<k>→"ext:<插件>"，cfg:<插件>:<k>→"cfg:<插件>"，
//          seal.vars 的 u:/g:/G: → "shared"（故意跨插件共享），其余 → "misc"。
std::string JsPluginManager::kvNamespace(const std::string& key) {
    auto twoColon = [&](const std::string& prefix) -> std::string {
        // 取 prefix + 第二段（插件名），即第二个冒号之前的整段
        size_t p2 = key.find(':', prefix.size());
        return (p2 == std::string::npos) ? key : key.substr(0, p2);
    };
    if (key.rfind("ext:", 0) == 0) return twoColon("ext:");
    if (key.rfind("cfg:", 0) == 0) return twoColon("cfg:");
    if (key.rfind("u:", 0) == 0 || key.rfind("g:", 0) == 0 || key.rfind("G:", 0) == 0) return "shared";
    return "misc";
}

void JsPluginManager::openKvStore() {
    std::lock_guard<std::mutex> lk(kvMutex_);
    kv_.clear();
    std::error_code ec; fs::create_directories("data", ec);
    if (sqlite3_open("data/plugins.db", &kvDb_) != SQLITE_OK) {
        DICE_LOG_ERROR("JsPluginManager: 无法打开 data/plugins.db：{}", kvDb_ ? sqlite3_errmsg(kvDb_) : "open failed");
        if (kvDb_) { sqlite3_close(kvDb_); kvDb_ = nullptr; }
        return;
    }
    char* err = nullptr;
    sqlite3_exec(kvDb_, "PRAGMA journal_mode=WAL; PRAGMA synchronous=NORMAL;", nullptr, nullptr, nullptr);
    if (sqlite3_exec(kvDb_,
            "CREATE TABLE IF NOT EXISTS js_kv (k TEXT PRIMARY KEY, ns TEXT, v TEXT) WITHOUT ROWID;"
            "CREATE INDEX IF NOT EXISTS idx_js_kv_ns ON js_kv(ns);",
            nullptr, nullptr, &err) != SQLITE_OK) {
        DICE_LOG_ERROR("JsPluginManager: 建表失败：{}", err ? err : "?");
        sqlite3_free(err);
    }

    // 一次性迁移旧的 data/js_kv.json（若库为空且文件存在）→ 之后改名备份。
    bool empty = true;
    sqlite3_stmt* cst = nullptr;
    if (sqlite3_prepare_v2(kvDb_, "SELECT COUNT(*) FROM js_kv;", -1, &cst, nullptr) == SQLITE_OK) {
        if (sqlite3_step(cst) == SQLITE_ROW) empty = (sqlite3_column_int(cst, 0) == 0);
        sqlite3_finalize(cst);
    }
    if (empty && fs::exists("data/js_kv.json")) {
        std::ifstream f("data/js_kv.json", std::ios::binary);
        try {
            json j; f >> j; f.close();
            if (j.is_object()) {
                sqlite3_exec(kvDb_, "BEGIN;", nullptr, nullptr, nullptr);
                sqlite3_stmt* ins = nullptr;
                sqlite3_prepare_v2(kvDb_, "INSERT OR REPLACE INTO js_kv(k,ns,v) VALUES(?,?,?);", -1, &ins, nullptr);
                int n = 0;
                for (auto& [k, v] : j.items()) {
                    if (!v.is_string()) continue;
                    std::string val = v.get<std::string>(), ns = kvNamespace(k);
                    sqlite3_bind_text(ins, 1, k.c_str(),   -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(ins, 2, ns.c_str(),  -1, SQLITE_TRANSIENT);
                    sqlite3_bind_text(ins, 3, val.c_str(), -1, SQLITE_TRANSIENT);
                    sqlite3_step(ins); sqlite3_reset(ins); ++n;
                }
                sqlite3_finalize(ins);
                sqlite3_exec(kvDb_, "COMMIT;", nullptr, nullptr, nullptr);
                DICE_LOG_INFO("JsPluginManager: 已从 js_kv.json 迁移 {} 条数据到 plugins.db", n);
            }
        } catch (...) { DICE_LOG_WARN("JsPluginManager: js_kv.json 迁移失败（已忽略）"); }
        std::error_code mec; fs::rename("data/js_kv.json", "data/js_kv.json.bak", mec);
    }

    // 装载到内存读缓存。
    sqlite3_stmt* sel = nullptr;
    if (sqlite3_prepare_v2(kvDb_, "SELECT k, v FROM js_kv;", -1, &sel, nullptr) == SQLITE_OK) {
        while (sqlite3_step(sel) == SQLITE_ROW) {
            const char* k = reinterpret_cast<const char*>(sqlite3_column_text(sel, 0));
            const char* v = reinterpret_cast<const char*>(sqlite3_column_text(sel, 1));
            if (k) kv_[k] = v ? v : "";
        }
        sqlite3_finalize(sel);
    }
}

std::string JsPluginManager::kvGet(const std::string& key, const std::string& def) const {
    std::lock_guard<std::mutex> lk(kvMutex_);
    auto it = kv_.find(key);
    return it == kv_.end() ? def : it->second;
}
void JsPluginManager::kvSet(const std::string& key, const std::string& val) {
    std::lock_guard<std::mutex> lk(kvMutex_);
    kv_[key] = val;                       // 读缓存同步
    if (!kvDb_) return;
    std::string ns = kvNamespace(key);
    sqlite3_stmt* up = nullptr;           // 单行 upsert：O(1)，与总数据量无关
    if (sqlite3_prepare_v2(kvDb_, "INSERT INTO js_kv(k,ns,v) VALUES(?,?,?) "
                                  "ON CONFLICT(k) DO UPDATE SET v=excluded.v, ns=excluded.ns;",
                           -1, &up, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(up, 1, key.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(up, 2, ns.c_str(),  -1, SQLITE_TRANSIENT);
        sqlite3_bind_text(up, 3, val.c_str(), -1, SQLITE_TRANSIENT);
        sqlite3_step(up);
        sqlite3_finalize(up);
    }
}
std::vector<std::pair<std::string, std::string>> JsPluginManager::kvByNamespace(const std::string& ns) const {
    std::lock_guard<std::mutex> lk(kvMutex_);
    std::vector<std::pair<std::string, std::string>> out;
    if (!kvDb_) return out;
    sqlite3_stmt* sel = nullptr;
    if (sqlite3_prepare_v2(kvDb_, "SELECT k, v FROM js_kv WHERE ns=? ORDER BY k;", -1, &sel, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(sel, 1, ns.c_str(), -1, SQLITE_TRANSIENT);
        while (sqlite3_step(sel) == SQLITE_ROW) {
            const char* k = reinterpret_cast<const char*>(sqlite3_column_text(sel, 0));
            const char* v = reinterpret_cast<const char*>(sqlite3_column_text(sel, 1));
            out.emplace_back(k ? k : "", v ? v : "");
        }
        sqlite3_finalize(sel);
    }
    return out;
}
int JsPluginManager::kvClearNamespace(const std::string& ns) {
    std::lock_guard<std::mutex> lk(kvMutex_);
    if (!kvDb_) return 0;
    // 先从内存缓存剔除（命中该 ns 的 key），再删库。
    for (auto it = kv_.begin(); it != kv_.end(); )
        it = (kvNamespace(it->first) == ns) ? kv_.erase(it) : std::next(it);
    int n = 0;
    sqlite3_stmt* del = nullptr;
    if (sqlite3_prepare_v2(kvDb_, "DELETE FROM js_kv WHERE ns=?;", -1, &del, nullptr) == SQLITE_OK) {
        sqlite3_bind_text(del, 1, ns.c_str(), -1, SQLITE_TRANSIENT);
        if (sqlite3_step(del) == SQLITE_DONE) n = sqlite3_changes(kvDb_);
        sqlite3_finalize(del);
    }
    return n;
}

void JsPluginManager::installGlobals() {
    JSValue g = JS_GetGlobalObject(ctx_);

    JSValue console = JS_NewObject(ctx_);
    for (const auto& [method, level] : std::vector<std::pair<const char*, LogLevel>>{
        {"log", LogLevel::Info}, {"info", LogLevel::Info}, {"debug", LogLevel::Debug},
        {"trace", LogLevel::Trace}, {"warn", LogLevel::Warn}, {"error", LogLevel::Error}})
        JS_SetPropertyStr(ctx_, console, method, JS_NewCFunctionMagic(ctx_, jsConsoleLog,
            method, 1, JS_CFUNC_generic_magic, static_cast<int>(level)));
    JS_SetPropertyStr(ctx_, g, "console", console);

    JS_SetPropertyStr(ctx_, g, "setTimeout",    JS_NewCFunction(ctx_, jsSetTimeout, "setTimeout", 2));
    JS_SetPropertyStr(ctx_, g, "setInterval",   JS_NewCFunction(ctx_, jsSetInterval, "setInterval", 2));
    JS_SetPropertyStr(ctx_, g, "clearTimeout",  JS_NewCFunction(ctx_, jsClearTimer, "clearTimeout", 1));
    JS_SetPropertyStr(ctx_, g, "clearInterval", JS_NewCFunction(ctx_, jsClearTimer, "clearInterval", 1));
    JS_SetPropertyStr(ctx_, g, "btoa", JS_NewCFunction(ctx_, jsBtoa, "btoa", 1));
    JS_SetPropertyStr(ctx_, g, "require", JS_NewCFunction(ctx_, jsRequire, "require", 1));   // G1: CommonJS require
    JS_SetPropertyStr(ctx_, g, "WebSocket", JS_NewCFunction(ctx_, jsWebSocketCtor, "WebSocket", 1));   // G2
    JS_SetPropertyStr(ctx_, g, "atob", JS_NewCFunction(ctx_, jsAtob, "atob", 1));
    JS_SetPropertyStr(ctx_, g, "fetch", JS_NewCFunction(ctx_, jsFetch, "fetch", 2));
    JS_SetPropertyStr(ctx_, g, "__dirname", JS_NewString(ctx_, ""));   // 海豹占位，防打包插件读 undefined

    JSValue ext = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, ext, "new",                 JS_NewCFunction(ctx_, jsExtNew, "new", 3));
    JS_SetPropertyStr(ctx_, ext, "find",                JS_NewCFunction(ctx_, jsExtFind, "find", 1));
    JS_SetPropertyStr(ctx_, ext, "newCmdItemInfo",      JS_NewCFunction(ctx_, jsNewCmdItemInfo, "newCmdItemInfo", 0));
    JS_SetPropertyStr(ctx_, ext, "newCmdExecuteResult", JS_NewCFunction(ctx_, jsNewCmdExecuteResult, "newCmdExecuteResult", 1));
    JS_SetPropertyStr(ctx_, ext, "register",            JS_NewCFunction(ctx_, jsExtRegister, "register", 1));
    JS_SetPropertyStr(ctx_, ext, "registerTask",        JS_NewCFunction(ctx_, jsRegisterTask, "registerTask", 7));
    // 配置项
    JS_SetPropertyStr(ctx_, ext, "newConfigItem",          JS_NewCFunction(ctx_, jsNewConfigItem, "newConfigItem", 0));
    JS_SetPropertyStr(ctx_, ext, "registerConfig",         JS_NewCFunction(ctx_, jsRegisterConfig, "registerConfig", 2));
    JS_SetPropertyStr(ctx_, ext, "getConfig",              JS_NewCFunction(ctx_, jsGetConfig, "getConfig", 2));
    JS_SetPropertyStr(ctx_, ext, "registerStringConfig",   JS_NewCFunction(ctx_, jsRegStrCfg, "registerStringConfig", 3));
    JS_SetPropertyStr(ctx_, ext, "registerIntConfig",      JS_NewCFunction(ctx_, jsRegIntCfg, "registerIntConfig", 3));
    JS_SetPropertyStr(ctx_, ext, "registerFloatConfig",    JS_NewCFunction(ctx_, jsRegFloatCfg, "registerFloatConfig", 3));
    JS_SetPropertyStr(ctx_, ext, "registerBoolConfig",     JS_NewCFunction(ctx_, jsRegBoolCfg, "registerBoolConfig", 3));
    JS_SetPropertyStr(ctx_, ext, "registerTemplateConfig", JS_NewCFunction(ctx_, jsRegTmplCfg, "registerTemplateConfig", 3));
    JS_SetPropertyStr(ctx_, ext, "registerOptionConfig",   JS_NewCFunction(ctx_, jsRegOptCfg, "registerOptionConfig", 4));
    JS_SetPropertyStr(ctx_, ext, "getStringConfig",        JS_NewCFunction(ctx_, jsGetStrCfg, "getStringConfig", 2));
    JS_SetPropertyStr(ctx_, ext, "getIntConfig",           JS_NewCFunction(ctx_, jsGetIntCfg, "getIntConfig", 2));
    JS_SetPropertyStr(ctx_, ext, "getFloatConfig",         JS_NewCFunction(ctx_, jsGetFloatCfg, "getFloatConfig", 2));
    JS_SetPropertyStr(ctx_, ext, "getBoolConfig",          JS_NewCFunction(ctx_, jsGetBoolCfg, "getBoolConfig", 2));
    JS_SetPropertyStr(ctx_, ext, "getTemplateConfig",      JS_NewCFunction(ctx_, jsGetTmplCfg, "getTemplateConfig", 2));
    JS_SetPropertyStr(ctx_, ext, "getOptionConfig",        JS_NewCFunction(ctx_, jsGetOptCfg, "getOptionConfig", 2));
    JS_SetPropertyStr(ctx_, ext, "unregisterConfig",       JS_NewCFunction(ctx_, jsNoop, "unregisterConfig", 1));

    JSValue seal = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, seal, "base64ToImage", JS_NewCFunction(ctx_, jsBase64ToImage, "base64ToImage", 1));   // G3
    JS_SetPropertyStr(ctx_, seal, "ext", ext);
    JS_SetPropertyStr(ctx_, seal, "replyToSender", JS_NewCFunction(ctx_, jsReplyToSender, "replyToSender", 3));
    JS_SetPropertyStr(ctx_, seal, "replyGroup",    JS_NewCFunction(ctx_, jsReplyGroup, "replyGroup", 3));
    JS_SetPropertyStr(ctx_, seal, "replyPerson",   JS_NewCFunction(ctx_, jsReplyPerson, "replyPerson", 3));
    JS_SetPropertyStr(ctx_, seal, "format",        JS_NewCFunction(ctx_, jsFormat, "format", 2));
    JS_SetPropertyStr(ctx_, seal, "formatTmpl",    JS_NewCFunction(ctx_, jsFormat, "formatTmpl", 2));
    JS_SetPropertyStr(ctx_, seal, "getVersion",    JS_NewCFunction(ctx_, jsGetVersion, "getVersion", 0));
    JS_SetPropertyStr(ctx_, seal, "setVarInt",     JS_NewCFunction(ctx_, jsVarIntSet, "setVarInt", 3));
    JS_SetPropertyStr(ctx_, seal, "setVarStr",     JS_NewCFunction(ctx_, jsVarStrSet, "setVarStr", 3));
    JSValue vars = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, vars, "intGet", JS_NewCFunction(ctx_, jsVarIntGet, "intGet", 2));
    JS_SetPropertyStr(ctx_, vars, "intSet", JS_NewCFunction(ctx_, jsVarIntSet, "intSet", 3));
    JS_SetPropertyStr(ctx_, vars, "strGet", JS_NewCFunction(ctx_, jsVarStrGet, "strGet", 2));
    JS_SetPropertyStr(ctx_, vars, "strSet", JS_NewCFunction(ctx_, jsVarStrSet, "strSet", 3));
    // computedGet/Set：v1 近似为字符串变量存取（暂无完整 rollvm 求值），保证不崩。
    JS_SetPropertyStr(ctx_, vars, "computedGet", JS_NewCFunction(ctx_, jsVarStrGet, "computedGet", 2));
    JS_SetPropertyStr(ctx_, vars, "computedSet", JS_NewCFunction(ctx_, jsVarStrSet, "computedSet", 3));
    JS_SetPropertyStr(ctx_, seal, "vars", vars);
    JSValue favor = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, favor, "get",  JS_NewCFunction(ctx_, jsFavorGet,  "get",  2));
    JS_SetPropertyStr(ctx_, favor, "set",  JS_NewCFunction(ctx_, jsFavorSet,  "set",  3));
    JS_SetPropertyStr(ctx_, favor, "add",  JS_NewCFunction(ctx_, jsFavorAdd,  "add",  3));
    JS_SetPropertyStr(ctx_, favor, "grow", JS_NewCFunction(ctx_, jsFavorGrow, "grow", 2));
    JS_SetPropertyStr(ctx_, seal, "favor", favor);
    JSValue deck = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, deck, "draw",   JS_NewCFunction(ctx_, jsDeckDraw, "draw", 3));
    JS_SetPropertyStr(ctx_, deck, "reload", JS_NewCFunction(ctx_, jsNoop, "reload", 0));
    JS_SetPropertyStr(ctx_, seal, "deck", deck);

    // 自定义规则 / 名片：v1 占位（返回对象 / 空操作），保证规则类插件能加载。
    JSValue gs = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, gs, "newTemplate",       JS_NewCFunction(ctx_, jsRuleTemplate, "newTemplate", 1));
    JS_SetPropertyStr(ctx_, gs, "newTemplateByYaml", JS_NewCFunction(ctx_, jsRuleTemplate, "newTemplateByYaml", 1));
    JS_SetPropertyStr(ctx_, seal, "gameSystem", gs);
    JSValue coc = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, coc, "newRule",            JS_NewCFunction(ctx_, jsNewObj, "newRule", 0));
    JS_SetPropertyStr(ctx_, coc, "newRuleCheckResult", JS_NewCFunction(ctx_, jsNewObj, "newRuleCheckResult", 0));
    JS_SetPropertyStr(ctx_, coc, "registerRule",       JS_NewCFunction(ctx_, jsRuleRegister, "registerRule", 1));
    JS_SetPropertyStr(ctx_, seal, "coc", coc);
    JS_SetPropertyStr(ctx_, seal, "setPlayerGroupCard",            JS_NewCFunction(ctx_, jsSetPlayerGroupCard, "setPlayerGroupCard", 2));
    JS_SetPropertyStr(ctx_, seal, "memberBan",  JS_NewCFunction(ctx_, jsMemberBan, "memberBan", 4));
    JS_SetPropertyStr(ctx_, seal, "memberKick", JS_NewCFunction(ctx_, jsMemberKick, "memberKick", 3));
    JS_SetPropertyStr(ctx_, seal, "applyPlayerGroupCardByTemplate", JS_NewCFunction(ctx_, jsApplyPlayerGroupCardByTemplate, "applyPlayerGroupCardByTemplate", 2));   // G5
    JS_SetPropertyStr(ctx_, seal, "newMessage", JS_NewCFunction(ctx_, jsNewMessage, "newMessage", 0));
    JS_SetPropertyStr(ctx_, seal, "getEndPoints", JS_NewCFunction(ctx_, jsGetEndPoints, "getEndPoints", 0));
    JS_SetPropertyStr(ctx_, seal, "getCtxProxyFirst", JS_NewCFunction(ctx_, jsGetCtxProxy, "getCtxProxyFirst", 2));
    JS_SetPropertyStr(ctx_, seal, "getCtxProxyAtPos", JS_NewCFunction(ctx_, jsGetCtxProxy, "getCtxProxyAtPos", 3));
    JS_SetPropertyStr(ctx_, seal, "createTempCtx", JS_NewCFunction(ctx_, jsCreateTempCtx, "createTempCtx", 2));
    JSValue ban = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, ban, "addBan",   JS_NewCFunction(ctx_, jsBanAdd, "addBan", 4));
    JS_SetPropertyStr(ctx_, ban, "addTrust", JS_NewCFunction(ctx_, jsBanAddTrust, "addTrust", 4));
    JS_SetPropertyStr(ctx_, ban, "remove",   JS_NewCFunction(ctx_, jsBanRemove, "remove", 2));
    JS_SetPropertyStr(ctx_, ban, "getList",  JS_NewCFunction(ctx_, jsBanGetList, "getList", 0));
    JS_SetPropertyStr(ctx_, ban, "getUser",  JS_NewCFunction(ctx_, jsBanGetUser, "getUser", 1));
    JS_SetPropertyStr(ctx_, seal, "ban", ban);

    JS_SetPropertyStr(ctx_, g, "seal", seal);

    JSValue dicenext = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, dicenext, "setGroupAddRequest",
        JS_NewCFunction(ctx_, jsSetGroupAddRequest, "setGroupAddRequest", 5));
    JS_SetPropertyStr(ctx_, dicenext, "setFriendAddRequest",
        JS_NewCFunction(ctx_, jsSetFriendAddRequest, "setFriendAddRequest", 4));
    JS_SetPropertyStr(ctx_, g, "dicenext", dicenext);

    JS_FreeValue(ctx_, g);
}

std::vector<std::string> JsPluginManager::extNamesForFile(const std::string& file) const {
    std::lock_guard<ScriptMutex> lk(mutex_);
    std::vector<std::string> names;
    if (rt_) JS_UpdateStackTop(rt_);
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        if (e.second != file) continue;
        std::string nm = getStrProp(ctx_, e.first, "name");
        if (!nm.empty() && std::find(names.begin(), names.end(), nm) == names.end())
            names.push_back(nm);
    }
    return names;
}

void JsPluginManager::registerExt(JSValueConst ext) {
    std::string extName = getStrProp(ctx_, ext, "name");
    // 实时派发：仅保存 ext 引用，派发时再读 cmdMap（与注册顺序无关）。
    exts_.push_back({ JS_DupValue(ctx_, ext), loadingFile_ });
    DICE_LOG_DEBUG("已注册扩展「{}」，来源脚本「{}」。", extName, loadingFile_);
}

int JsPluginManager::loadDir(const std::string& dir) {
    std::lock_guard<ScriptMutex> lk(mutex_);
    if (!ctx_ && !init()) return 0;
    return loadDirLocked(dir);
}

int JsPluginManager::loadDirLocked(const std::string& dir) {
    DirectoryRefresh refresh{*this};
    lastLoadErrors_ = 0;
    JS_UpdateStackTop(rt_);   // (re)load may run on a worker thread; re-baseline first
    dir_ = dir;   // remember for WebUI management (upload/toggle/delete + reload)
    // 规则类插件目录 data/mod（主目录的祖父目录 / mod），与主目录一并扫描。
    modDir_ = (fs::path(dir).parent_path().parent_path() / "mod").string();
    rulePluginFiles_.clear();
    gameSystemTemplates_.clear();
    suspendedFiles_.clear();
    jobsSuspended_ = false;
    int n = 0;

    // Pass 1: read every enabled (.js) file's source + metadata, from BOTH the main
    // plugin dir and data/mod (rule-compat plugins are migrated there).
    struct Entry { std::string src; PluginMeta meta; bool tooLarge = false; };
    std::vector<Entry> entries;
    auto scan = [&](const std::string& dstr, bool fromMod) {
        std::error_code e2;
        fs::path d = fs::path(std::u8string(dstr.begin(), dstr.end()));   // UTF-8（规则包中文目录安全）
        dice::legacy2::repairEncodedNames(d);
        if (!fs::is_directory(d, e2)) return;
        for (auto& e : fs::directory_iterator(d, e2)) {
            if (e2 || !e.is_regular_file() || (e.path().extension() != ".js" && e.path().extension() != ".ts")) continue;
            if (e.file_size() > 4 * 1024 * 1024) {
                DICE_LOG_ERROR("[js] plugin '{}' exceeds the 4 MiB source limit; skipped", dnx_u8str(e.path().filename()));
                PluginMeta meta;
                meta.name = dnx_u8str(e.path().stem()); meta.file = dnx_u8str(e.path().filename());
                meta.inMod = fromMod; meta.desc = "未加载：源文件超过 4 MiB 上限，请拆分模块后重试。";
                entries.push_back(Entry{{}, std::move(meta), true});
                continue;
            }
            std::ifstream f(e.path(), std::ios::binary);
            std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            PluginMeta meta = parseMeta(src);
            if (e.path().extension() == ".ts") src = jsTsToJs(src, dnx_u8str(e.path().filename()));   // G4: TS→JS
            if (meta.name.empty()) meta.name = dnx_u8str(e.path().stem());
            meta.file = dnx_u8str(e.path().filename());
            meta.inMod = fromMod;
            entries.push_back(Entry{std::move(src), std::move(meta)});
        }
    };
    scan(dir, false);
    if (!modDir_.empty() && modDir_ != dir) scan(modDir_, true);
    for (auto& ed : extraDirs_) scan(ed, false);   // 规则包附加 js 目录
    if (entries.empty()) return 0;

    // Pass 2: de-dupe by @name (NOT filename) — only the highest @version of each
    // name stays active; older same-name files are kept but marked superseded.
    std::map<std::string, size_t> winner;   // name -> index of current best
    for (size_t i = 0; i < entries.size(); ++i) {
        const std::string& nm = entries[i].meta.name;
        auto it = winner.find(nm);
        if (it == winner.end()) { winner[nm] = i; continue; }
        size_t& best = it->second;
        if (compareVersions(entries[best].meta.version, entries[i].meta.version) < 0) {
            entries[best].meta.superseded = true;
            entries[best].meta.supersededBy = entries[i].meta.version;
            best = i;
        } else {
            entries[i].meta.superseded = true;
            entries[i].meta.supersededBy = entries[best].meta.version;
        }
    }

    // Pass 3: register the winners; record all (superseded ones are listed but not run).
    for (auto& e : entries) {
        plugins_.push_back(e.meta);
        if (e.tooLarge) { ++lastLoadErrors_; continue; }
        if (e.meta.superseded) {
            DICE_LOG_INFO("[js] '{}' ({}) superseded by v{} — not activated",
                          e.meta.file, e.meta.version, e.meta.supersededBy);
            continue;
        }
        loadingFile_ = e.meta.file;
        ProcessingScope logScope(loggingSource(e.meta.file, "加载"), "插件加载");
        ScriptFaultScope fault(suspendedFiles_, e.meta.file);
        LogOperation operation(DICE_LOG_SOURCE, "js", "load_plugin", "file=" + e.meta.file);
        // 每个插件包进独立函数作用域，避免多文件顶层 let/const（如 ext）互相冲突；
        // 并提供 module/exports（部分插件是打包过的 CommonJS 模块）。
        std::string wrapped = "(function(){const module={exports:{}};const exports=module.exports;\n"
                              + e.src + "\n})();";
        JSValue r = JS_Eval(ctx_, wrapped.c_str(), wrapped.size(), e.meta.file.c_str(), JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(r)) {
            JSValue exc = JS_GetException(ctx_);
            ++lastLoadErrors_;
            logPluginFailure("加载", jsErrorDetails(ctx_, exc));
            operation.fail("file=" + e.meta.file + " script evaluation failed", true);
            JS_FreeValue(ctx_, exc);
        } else { ++n; }
        JS_FreeValue(ctx_, r);
        if (!drainJobs()) { ++lastLoadErrors_; operation.partial("脚本加载后的异步任务未正常完成"); }
        loadingFile_.clear();
    }

    // SealDice marks extensions loaded only after every script has evaluated,
    // preserving cross-plugin lookup/order semantics for onLoad().
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        JS_SetPropertyStr(ctx_, e.first, "isLoaded", JS_NewBool(ctx_, 1));
        JSValue fn = JS_GetPropertyStr(ctx_, e.first, "onLoad");
        if (JS_IsFunction(ctx_, fn)) {
            ProcessingScope logScope(loggingSource(e.second, "onLoad"), "插件初始化");
            LogOperation operation(DICE_LOG_SOURCE, "js", "on_load", "file=" + e.second);
            JSValue r = JS_Call(ctx_, fn, e.first, 0, nullptr);
            if (JS_IsException(r)) {
                pendingFailed_ = true;
                JSValue exc = JS_GetException(ctx_);
                ++lastLoadErrors_;
                logPluginFailure("初始化", jsErrorDetails(ctx_, exc));
                operation.fail("file=" + e.second + " onLoad callback failed", true);
                JS_FreeValue(ctx_, exc);
            }
            if (!drainJobs()) { ++lastLoadErrors_; operation.partial("初始化回调的异步任务未正常完成"); }
            if (logRejectedPromise(ctx_, r, "插件初始化回调")) {
                ++lastLoadErrors_;
                operation.fail("初始化回调返回了拒绝的 Promise", true);
            }
            JS_FreeValue(ctx_, r);
        }
        JS_FreeValue(ctx_, fn);
    }
    if (!drainJobs()) ++lastLoadErrors_;

    // eval 后 rulePluginFiles_ 已填好 → 标记规则类，并把仍在主目录的规则类插件
    // 迁移到 data/mod（已加载在内存，移动文件不影响本次运行；下次 reload 从 mod 加载）。
    for (auto& p : plugins_) if (rulePluginFiles_.count(p.file)) p.ruleCompat = true;
    if (!modDir_.empty() && modDir_ != dir) {
        for (auto& p : plugins_) {
            if (!p.ruleCompat || p.inMod || p.superseded) continue;
            std::error_code mec;
            fs::path from = fs::path(dir) / p.file, to = fs::path(modDir_) / p.file;
            if (!fs::exists(from, mec)) continue;
            fs::create_directories(modDir_, mec);
            if (fs::exists(to, mec)) continue;     // 同名已存在 → 不覆盖
            fs::rename(from, to, mec);
            if (!mec) { p.inMod = true; DICE_LOG_INFO("[js] rule plugin '{}' migrated to {}", p.file, modDir_); }
        }
    }
    if (lastLoadErrors_ > 0) DICE_LOG_WARN("插件扫描结束：已读取 {} 个脚本；{} 项加载或初始化失败。主目录「{}」，规则目录「{}」。", n, lastLoadErrors_, dir, modDir_);
    else DICE_LOG_SUCCESS("插件加载完成：{} 个脚本；主目录「{}」，规则目录「{}」。", n, dir, modDir_);
    return n;
}

int64_t JsPluginManager::addTimer(JSValue cb, double delaySec, double intervalSec) {
    // Caller holds mutex_. Guard against abuse (runaway timers / too-fast intervals).
    if (timers_.size() >= 256 || !scheduler_) { if (ctx_) JS_FreeValue(ctx_, cb); return 0; }
    if (intervalSec > 0 && intervalSec < 0.2) intervalSec = 0.2;   // min 200ms
    if (delaySec < 0) delaySec = 0;
    int64_t id = ++timerSeq_;
    timers_[id] = Timer{cb, intervalSec, loggingContextForCall()};
    scheduler_(delaySec, [this, id] { fireTimer(id); });
    return id;
}

void JsPluginManager::clearTimer(int64_t id) {   // caller holds mutex_
    auto it = timers_.find(id);
    if (it != timers_.end()) { if (ctx_) JS_FreeValue(ctx_, it->second.cb); timers_.erase(it); }
}

void JsPluginManager::fireTimer(int64_t id) {
    std::lock_guard<ScriptMutex> lk(mutex_);
    DirectoryRefresh refresh{*this};
    auto it = timers_.find(id);
    if (it == timers_.end() || !ctx_) return;     // cleared, or runtime gone (reload)
    JS_UpdateStackTop(rt_);
    JSValue cb = JS_DupValue(ctx_, it->second.cb); // clearInterval may free its own timer
    double interval = it->second.intervalSec;
    auto context = it->second.context;
    context.trigger = "JS 定时器 #" + std::to_string(id);
    ProcessingScope logScope(std::move(context));
    bool prev = capturing_; capturing_ = false;   // timer runs outside a message turn → replies route
    JSValue r = JS_Call(ctx_, cb, JS_UNDEFINED, 0, nullptr);
    const bool failed = JS_IsException(r);
    if (failed) {
        JSValue e = JS_GetException(ctx_);
        logPluginFailure("运行定时回调", jsErrorDetails(ctx_, e));
        JS_FreeValue(ctx_, e);
    }
    const bool jobsFinished = drainJobs();
    const bool rejected = logRejectedPromise(ctx_, r, "定时回调");
    const bool pending = JS_PromiseState(ctx_, r) == JS_PROMISE_PENDING;
    if (!failed && !rejected && jobsFinished && !ScriptExecution::expired())
        for (const auto& source : activeProcessingContext.sources) logProcessingResult(source,
            pending ? "定时回调已进入异步等待，尚未执行完成" : "定时回调执行完成", activeProcessingContext.trigger);
    JS_FreeValue(ctx_, r);
    JS_FreeValue(ctx_, cb);
    capturing_ = prev;
    it = timers_.find(id);                          // callback may have cleared itself
    if (it == timers_.end()) return;
    if (interval > 0 && !failed && !ScriptExecution::expired()) { scheduler_(interval, [this, id] { fireTimer(id); }); }   // re-arm
    else { JS_FreeValue(ctx_, it->second.cb); timers_.erase(it); }               // one-shot
}

void JsPluginManager::routeReply(const std::string& adapterId, const std::string& platform, bool isPrivate,
                                 const std::string& groupId, const std::string& userId, const std::string& text) {
    OutboundScope newOutput(nullptr);
    if (sender_ && !(isPrivate ? userId : groupId).empty()) sender_(adapterId, platform, isPrivate, groupId, userId, text);
}

ProcessingSource JsPluginManager::loggingSource(const std::string& file, const std::string& entry) const {
    const PluginMeta* matched = nullptr;
    for (const auto& plugin : plugins_) if (plugin.file == file && !plugin.superseded) {
        if (matched && matched->name != plugin.name)
            return {"JS 插件", "来源文件重名，无法可靠区分", file, entry};
        matched = &plugin;
    }
    if (matched) return {"JS 插件", matched->name.empty() ? file : matched->name, file, entry};
    return {"JS 插件", file.empty() ? "未识别插件" : file, file, entry};
}

ProcessingContext JsPluginManager::loggingContextForCall() const {
    // Inspect the actual executing JS bytecode's filename, not the most recently
    // invoked plugin. This also distinguishes await continuations resumed by a
    // different plugin's timer and direct cross-plugin calls.
    for (int frame = 0; ctx_ && frame < 8; ++frame) {
        const JSAtom atom = JS_GetScriptOrModuleName(ctx_, frame);
        if (atom == JS_ATOM_NULL) continue;
        const char* name = JS_AtomToCString(ctx_, atom);
        const std::string file = name ? name : "";
        if (name) JS_FreeCString(ctx_, name);
        JS_FreeAtom(ctx_, atom);
        for (const auto& plugin : plugins_) if (plugin.file == file) {
            auto context = activeProcessingContext;
            const std::string entry = !context.sources.empty() && context.sources[0].file == file
                ? context.sources[0].entry : "异步或跨插件调用";
            context.sources = {loggingSource(file, entry)};
            return context;
        }
    }
    return activeProcessingContext;
}

JSValue JsPluginManager::findExt(const std::string& name) const {
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        if (getStrProp(ctx_, e.first, "name") == name) return JS_DupValue(ctx_, e.first);
    }
    return JS_NULL;
}

bool JsPluginManager::hasCommand(const std::string& word) {
    Message message;
    message.type = MessageType::kPrivate;   // no group gate for the legacy query
    return hasCommand(message, word);
}

bool JsPluginManager::hasCommand(const Message& message, const std::string& word) {
    std::lock_guard<ScriptMutex> lk(mutex_);
    if (!ctx_ || word.empty()) return false;
    JS_UpdateStackTop(rt_);
    const std::string groupId = message.type == MessageType::kPrivate
        ? std::string() : message.targetId;
    bool found = false;
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        if (groupGate_ && !groupId.empty() && !e.second.empty()
            && !groupGate_(message.platform, groupId, "js:" + e.second, message.adapterId)) continue;
        JSValue cmdMap = JS_GetPropertyStr(ctx_, e.first, "cmdMap");
        if (JS_IsObject(cmdMap)) {
            for (const std::string& candidate : {word, "." + word, "。" + word, "!" + word, "！" + word}) {
                JSValue c = JS_GetPropertyStr(ctx_, cmdMap, candidate.c_str());
                found = JS_IsObject(c);
                JS_FreeValue(ctx_, c);
                if (found) break;
            }
        }
        JS_FreeValue(ctx_, cmdMap);
        if (found) break;
    }
    return found;
}

std::string JsPluginManager::commandPrefix(const Message& message, const std::string& word, const std::vector<std::string>& files) {
    std::lock_guard<ScriptMutex> lk(mutex_);
    if (!ctx_ || word.empty()) return {};
    JS_UpdateStackTop(rt_);
    const std::string groupId = message.type == MessageType::kPrivate ? std::string() : message.targetId;
    const auto lowered = plugin_command_priority::lowerAscii(word);
    std::string best;
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        if (!files.empty() && std::find(files.begin(), files.end(), e.second) == files.end()) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        if (groupGate_ && !groupId.empty() && !e.second.empty()
            && !groupGate_(message.platform, groupId, "js:" + e.second, message.adapterId)) continue;
        JSValue cmdMap = JS_GetPropertyStr(ctx_, e.first, "cmdMap");
        JSPropertyEnum* tab = nullptr; uint32_t len = 0;
        if (JS_IsObject(cmdMap)
            && JS_GetOwnPropertyNames(ctx_, &tab, &len, cmdMap, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
            for (uint32_t i = 0; i < len; ++i) {
                const char* raw = JS_AtomToCString(ctx_, tab[i].atom);
                std::string name = raw ? raw : "";
                if (raw) JS_FreeCString(ctx_, raw);
                for (const char* prefix : {".", "。", "!", "！"})
                    if (name.rfind(prefix, 0) == 0) { name.erase(0, std::string(prefix).size()); break; }
                if (name.size() > best.size() && lowered.rfind(plugin_command_priority::lowerAscii(name), 0) == 0)
                    best = name;
            }
            JS_FreePropertyEnum(ctx_, tab, len);
        }
        JS_FreeValue(ctx_, cmdMap);
    }
    return best;
}

int JsPluginManager::compareVersions(const std::string& a, const std::string& b) {
    auto split = [](const std::string& s) {
        std::vector<std::string> out; std::string cur;
        for (char c : s) { if (c == '.') { out.push_back(cur); cur.clear(); } else cur += c; }
        out.push_back(cur);
        return out;
    };
    auto va = split(a), vb = split(b);
    size_t n = (std::max)(va.size(), vb.size());
    for (size_t i = 0; i < n; ++i) {
        std::string sa = i < va.size() ? va[i] : "0";
        std::string sb = i < vb.size() ? vb[i] : "0";
        bool na = !sa.empty() && std::all_of(sa.begin(), sa.end(), ::isdigit);
        bool nb = !sb.empty() && std::all_of(sb.begin(), sb.end(), ::isdigit);
        if (na && nb) {
            long long ia = 0, ib = 0;
            try { ia = std::stoll(sa); ib = std::stoll(sb); } catch (...) {}
            if (ia != ib) return ia < ib ? -1 : 1;
        } else if (sa != sb) {
            return sa < sb ? -1 : 1;
        }
    }
    return 0;
}

int JsPluginManager::reload(const std::string& dir) {
    LogOperation operation(DICE_LOG_SOURCE, "js", "reload");
    // Hold the mutex across the WHOLE teardown+reload so a live message running on
    // the adapter thread can't use ctx_/rt_ while we free and rebuild them.
    std::lock_guard<ScriptMutex> lk(mutex_);
    operation.phase("runtime_lock_acquired");
    freeRuntime();
    plugins_.clear();
    configs_.clear();
    if (!init()) { operation.fail("runtime initialization failed"); return 0; }
    // 与 Lua 一致：规则包删除会使附加目录瞬间消失。加载中的异常必须留在
    // 插件层处理，不能把 HTTP 处理线程或骰娘主服务带进半重载状态。
    try {
        const int count = loadDirLocked(dir);
        operation.detail("loaded=" + std::to_string(count));
        if (lastLoadErrors_) operation.partial(std::to_string(lastLoadErrors_) + " 项插件加载或初始化失败，其余已载入");
        return count;
    } catch (const std::exception& e) {
        DICE_LOG_ERROR("[js] reload failed; runtime remains available with no newly loaded plugins: {}", e.what());
        operation.fail("plugin scan failed");
    } catch (...) {
        DICE_LOG_ERROR("[js] reload failed with an unknown error; runtime remains available with no newly loaded plugins");
        operation.fail("plugin scan failed");
    }
    return 0;
}

std::optional<std::string> JsPluginManager::evalString(const std::string& script) {
    std::lock_guard<ScriptMutex> lk(mutex_);
    DirectoryRefresh refresh{*this};
    if (!ctx_) return std::nullopt;
    ProcessingScope logScope(ProcessingSource{"JS 脚本", "临时执行", "<card-template>", "求值"});
    JS_UpdateStackTop(rt_);
    JSValue r = JS_Eval(ctx_, script.c_str(), script.size(), "<card-template>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(r)) {
        JSValue exc = JS_GetException(ctx_);
        DICE_LOG_WARN("[js] evalString error: {}", jsErrorDetails(ctx_, exc));
        JS_FreeValue(ctx_, exc);
        JS_FreeValue(ctx_, r);
        return std::nullopt;
    }
    std::string out = toStr(ctx_, r);
    JS_FreeValue(ctx_, r);
    if (ScriptExecution::expired()) { JS_FreeValue(ctx_, JS_GetException(ctx_)); return std::nullopt; }
    return out;
}

void JsPluginManager::addConfig(const std::string& ext, const std::string& key, const std::string& type,
                                const std::string& def, const std::string& description,
                                const std::string& optionsJson) {
    // Stamp the source file from the plugin currently being loaded (loadingFile_).
    // De-dupe on ext+key in case a plugin registers the same item twice.
    for (auto& c : configs_) if (c.ext == ext && c.key == key) return;
    configs_.push_back(ConfigItem{loadingFile_, ext, key, type, def, description, optionsJson});
}

std::vector<JsPluginManager::ConfigItem> JsPluginManager::configs() const {
    std::lock_guard<ScriptMutex> lk(mutex_);
    return configs_;
}

bool JsPluginManager::drainJobs() {
    if (!rt_ || jobsSuspended_) return !jobsSuspended_;
    JSContext* cctx = nullptr;
    // Bounded loop: run queued promise jobs until none remain (or error).
    for (int i = 0; i < 100000; ++i) {
        if (ScriptExecution::expired()) {
            jobsSuspended_ = true;
            if (capturing_) pendingFailed_ = true;
            DICE_LOG_ERROR("JS 异步任务队列因执行超时已暂停，请重载插件恢复。");
            return false;
        }
        int err = JS_ExecutePendingJob(rt_, &cctx);
        if (err == 0) return true;      // no more jobs
        if (err < 0) {                  // a job threw — surface and stop
            if (capturing_) pendingFailed_ = true;
            ProcessingScope unknown(ProcessingSource{"JS 异步任务", "归属以脚本堆栈为准", "", "Promise"});
            if (ScriptExecution::expired()) jobsSuspended_ = true;
            JSValue exc = JS_GetException(cctx ? cctx : ctx_);
            DICE_LOG_ERROR("JS 异步任务执行失败：{}", jsErrorDetails(cctx ? cctx : ctx_, exc));
            JS_FreeValue(cctx ? cctx : ctx_, exc);
            return false;
        }
    }
    return false;
}

std::vector<JsPluginManager::PluginMeta> JsPluginManager::listAll() const {
    std::lock_guard<ScriptMutex> lk(mutex_);
    std::vector<PluginMeta> out = plugins_;   // loaded (enabled) ones
    // Count commands per source file by enumerating each ext's live cmdMap
    // (some plugins add commands after register, so count now, not at load).
    if (ctx_) {
        JS_UpdateStackTop(rt_);
        std::unordered_map<std::string, std::vector<std::string>> cmdNames;
        for (auto& e : exts_) {
            if (suspendedFiles_.count(e.second)) continue;
            ScriptFaultScope fault(suspendedFiles_, e.second);
            JSValue cmdMap = JS_GetPropertyStr(ctx_, e.first, "cmdMap");
            if (JS_IsObject(cmdMap)) {
                JSPropertyEnum* tab = nullptr; uint32_t len = 0;
                if (JS_GetOwnPropertyNames(ctx_, &tab, &len, cmdMap,
                                           JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                    auto& vec = cmdNames[e.second];
                    for (uint32_t i = 0; i < len; ++i) {
                        JSValue nm = JS_AtomToString(ctx_, tab[i].atom);
                        vec.push_back(toStr(ctx_, nm));
                        JS_FreeValue(ctx_, nm);
                        JS_FreeAtom(ctx_, tab[i].atom);
                    }
                    js_free(ctx_, tab);
                }
            }
            JS_FreeValue(ctx_, cmdMap);
        }
        for (auto& p : out) {
            auto it = cmdNames.find(p.file);
            if (it != cmdNames.end()) { p.commandList = it->second; p.commands = (int)it->second.size(); }
        }
    }
    // Append any disabled files (`*.js.disabled`) from BOTH dirs so the WebUI can
    // re-enable them. Disabled files aren't run → detect rule-compat statically.
    auto scanDisabled = [&](const std::string& d, bool fromMod) {
        std::error_code ec;
        if (d.empty() || !fs::is_directory(d, ec)) return;
        for (auto& e : fs::directory_iterator(d, ec)) {
            if (ec || !e.is_regular_file()) continue;
            std::string fname = dnx_u8str(e.path().filename());
            if (fname.size() < 12 || fname.substr(fname.size() - 12) != ".js.disabled") continue;
            if (e.file_size() > 4 * 1024 * 1024) {
                PluginMeta meta;
                meta.name = dnx_u8str(e.path().stem().stem()); meta.file = fname;
                meta.enabled = false; meta.inMod = fromMod;
                meta.desc = "源文件超过 4 MiB 上限，请拆分模块后启用。";
                out.push_back(std::move(meta));
                continue;
            }
            std::ifstream f(e.path(), std::ios::binary);
            std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            PluginMeta m = parseMeta(src);
            if (m.name.empty()) m.name = dnx_u8str(e.path().stem().stem());  // strip .js.disabled
            m.file = fname;
            m.enabled = false;
            m.inMod = fromMod;
            m.ruleCompat = src.find("gameSystem.newTemplate") != std::string::npos
                        || src.find("coc.registerRule") != std::string::npos;
            out.push_back(m);
        }
    };
    scanDisabled(dir_, false);
    if (!modDir_.empty() && modDir_ != dir_) scanDisabled(modDir_, true);
    for (auto& plugin : out) if (suspendedFiles_.count(plugin.file))
        plugin.desc += "\n已暂停：插件执行超时。请修复插件后重载。";
    return out;
}

// 定位某插件文件实际所在目录（主目录或 data/mod），找不到则回退主目录。
std::string JsPluginManager::dirForFile(const std::string& file) const {
    std::lock_guard<ScriptMutex> lk(mutex_);
    std::error_code ec;
    std::string base = file;
    if (base.size() > 9 && base.substr(base.size() - 9) == ".disabled") base = base.substr(0, base.size() - 9);
    for (const std::string& d : { dir_, modDir_ }) {
        if (d.empty()) continue;
        if (fs::exists(fs::path(d) / file, ec) || fs::exists(fs::path(d) / base, ec)
            || fs::exists(fs::path(d) / (base + ".disabled"), ec)) return d;
    }
    return dir_.empty() ? std::string("data/plugins/js") : dir_;
}

// Descriptors of ordinary objects cannot execute accessors. Proxies are
// deliberately omitted: even ownKeys/getOwnPropertyDescriptor can run JS.
static JSValue directoryData(JSContext* ctx, JSValueConst object, JSAtom atom) {
    if (!JS_IsObject(object) || JS_IsProxy(object)) return JS_UNDEFINED;
    JSPropertyDescriptor descriptor{0,JS_UNDEFINED,JS_UNDEFINED,JS_UNDEFINED};
    const int found = JS_GetOwnProperty(ctx, &descriptor, object, atom);
    if (found < 0) JS_FreeValue(ctx, JS_GetException(ctx));
    if (found != 1) return JS_UNDEFINED;
    JSValue value = descriptor.value;
    if (descriptor.flags & JS_PROP_GETSET) { JS_FreeValue(ctx, value); value = JS_UNDEFINED; }
    JS_FreeValue(ctx, descriptor.getter); JS_FreeValue(ctx, descriptor.setter);
    return value;
}

void JsPluginManager::refreshDirectoryLocked() {
    if (!ctx_) { std::atomic_store(&directory_, DirectorySnapshot{}); return; }
    auto snapshot = std::make_shared<std::vector<DirectoryEntry>>();
    const JSAtom mapAtom = JS_NewAtom(ctx_, "cmdMap"), solveAtom = JS_NewAtom(ctx_, "solve");
    size_t visited = 0;
    for (const auto& [extension, file] : exts_) {
        if (suspendedFiles_.contains(file)) continue;
        JSValue map = directoryData(ctx_, extension, mapAtom);
        if (JS_IsObject(map) && !JS_IsProxy(map)) {
            JSPropertyEnum* names = nullptr; uint32_t length = 0;
            if (JS_GetOwnPropertyNames(ctx_, &names, &length, map, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                for (uint32_t i = 0; i < length; ++i) {
                    if (++visited <= 8192) {
                        JSValue command = directoryData(ctx_, map, names[i].atom);
                        JSValue solve = directoryData(ctx_, command, solveAtom);
                        if (JS_IsFunction(ctx_, solve) && !JS_IsProxy(solve)) {
                            const char* name = JS_AtomToCString(ctx_, names[i].atom);
                            if (name) {
                                const std::string text(name);
                                if (!text.empty() && text.size() <= 128 && text.find_first_of("\r\n\t \x1f") == std::string::npos)
                                    snapshot->push_back({file,text});
                                JS_FreeCString(ctx_, name);
                            }
                        }
                        JS_FreeValue(ctx_, solve); JS_FreeValue(ctx_, command);
                    }
                    JS_FreeAtom(ctx_, names[i].atom);
                }
                js_free(ctx_, names);
            } else JS_FreeValue(ctx_, JS_GetException(ctx_));
        }
        JS_FreeValue(ctx_, map);
        if (visited >= 8192) break;
    }
    JS_FreeAtom(ctx_, mapAtom); JS_FreeAtom(ctx_, solveAtom);
    std::atomic_store(&directory_, DirectorySnapshot(std::move(snapshot)));
}

std::vector<std::string> JsPluginManager::directoryTriggers(const Message& message) const {
    std::set<std::string> commands;
    const auto snapshot = std::atomic_load(&directory_);
    if (!snapshot) return {};
    const auto group = message.type == MessageType::kPrivate ? std::string() : message.targetId;
    std::map<std::string,bool> allowed;
    for (const auto& entry : *snapshot) {
        if (!allowed.contains(entry.file)) allowed[entry.file] = !groupGate_ || group.empty() || entry.file.empty()
            || groupGate_(message.platform, group, "js:" + entry.file, message.adapterId);
        if (!allowed[entry.file]) continue;
        commands.insert(entry.command);
    }
    return {commands.begin(),commands.end()};
}

std::vector<JsPluginManager::CmdHelp> JsPluginManager::commandHelps() const {
    std::lock_guard<ScriptMutex> lk(mutex_);
    std::vector<CmdHelp> out;
    if (!ctx_) return out;
    JS_UpdateStackTop(rt_);
    std::unordered_map<std::string, std::string> fileName;   // 源文件 → 插件显示名
    for (auto& p : plugins_) fileName[p.file] = p.name.empty() ? p.file : p.name;
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        std::string pname = fileName.count(e.second) ? fileName[e.second] : e.second;
        JSValue cmdMap = JS_GetPropertyStr(ctx_, e.first, "cmdMap");
        if (JS_IsObject(cmdMap)) {
            JSPropertyEnum* tab = nullptr; uint32_t len = 0;
            if (JS_GetOwnPropertyNames(ctx_, &tab, &len, cmdMap,
                                       JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) == 0) {
                for (uint32_t i = 0; i < len; ++i) {
                    JSValue nm = JS_AtomToString(ctx_, tab[i].atom);
                    std::string cn = toStr(ctx_, nm); JS_FreeValue(ctx_, nm);
                    JSValue c = JS_GetPropertyStr(ctx_, cmdMap, cn.c_str());
                    std::string h; if (JS_IsObject(c)) h = getStrProp(ctx_, c, "help");
                    JS_FreeValue(ctx_, c);
                    if (!cn.empty()) out.push_back({pname, cn, h});
                    JS_FreeAtom(ctx_, tab[i].atom);
                }
                js_free(ctx_, tab);
            }
        }
        JS_FreeValue(ctx_, cmdMap);
    }
    return out;
}

JsPluginManager::UpdateInfo JsPluginManager::checkUpdate(const std::string& file) const {
    UpdateInfo info;
    if (!updateFetch_) { info.error = "update fetch not available"; return info; }
    std::string dir = pluginDir();
    if (dir.empty()) dir = "data/plugins/js";
    std::ifstream f(fs::path(dir) / file, std::ios::binary);
    if (!f) { info.error = "file not found"; return info; }
    std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    PluginMeta local = parseMeta(src);
    info.current = local.version;
    info.updateUrl = local.updateUrl;
    if (local.updateUrl.empty()) { info.error = "plugin declares no @updateUrl"; return info; }

    int status = 0;
    std::string remote = updateFetch_(local.updateUrl, status);
    if (status != 200 || remote.empty()) { info.error = "fetch failed (status " + std::to_string(status) + ")"; return info; }
    PluginMeta rmeta = parseMeta(remote);
    info.latest = rmeta.version;
    info.ok = true;
    info.hasUpdate = !info.latest.empty() && compareVersions(info.current, info.latest) < 0;
    return info;
}


bool JsPluginManager::deletePlugin(const std::string& file, std::string& err) {
    std::lock_guard<ScriptMutex> lk(mutex_);
    std::string dir = dirForFile(file);
    std::error_code ec;
    if (!fs::remove(fs::path(dir) / file, ec)) {
        err = ec ? ec.message() : std::string("delete failed");
        return false;
    }
    // 清理该插件的配置命名空间（ext:<name>:*），防卸载后配置残留/复活。
    std::string name = file;
    if (auto p = name.find_last_of('.'); p != std::string::npos) name = name.substr(0, p);
    kvClearNamespace("ext:" + name);
    return true;
}
bool JsPluginManager::updatePlugin(const std::string& file, std::string& err) {
    if (!updateFetch_) { err = "update fetch not available"; return false; }
    std::string dir = pluginDir();
    if (dir.empty()) dir = "data/plugins/js";
    std::ifstream f(fs::path(dir) / file, std::ios::binary);
    if (!f) { err = "file not found"; return false; }
    std::string src((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    PluginMeta local = parseMeta(src);
    if (local.updateUrl.empty()) { err = "plugin declares no @updateUrl"; return false; }
    int status = 0;
    std::string remote = updateFetch_(local.updateUrl, status);
    if (status != 200 || remote.empty()) { err = "fetch failed (status " + std::to_string(status) + ")"; return false; }
    // Sanity: the fetched content should itself be a plugin (has a UserScript name).
    PluginMeta rmeta = parseMeta(remote);
    if (rmeta.name.empty()) { err = "downloaded content is not a valid plugin"; return false; }
    std::ofstream out(fs::path(dir) / file, std::ios::binary | std::ios::trunc);
    if (!out) { err = "cannot write file"; return false; }
    out << remote;
    return true;
}

JsPluginManager::PluginMeta JsPluginManager::parseMeta(const std::string& src) {
    PluginMeta m;
    std::istringstream iss(src);
    std::string line; int scanned = 0;
    while (std::getline(iss, line) && scanned < 40) {
        ++scanned;
        auto at = line.find("// @");
        if (at == std::string::npos) continue;
        std::string rest = line.substr(at + 4);
        auto sp = rest.find_first_of(" \t");
        if (sp == std::string::npos) continue;
        std::string key = rest.substr(0, sp);
        std::string val = rest.substr(sp);
        val.erase(0, val.find_first_not_of(" \t"));
        if (auto e = val.find_last_not_of(" \t\r\n"); e != std::string::npos) val.erase(e + 1);
        if (key == "name") m.name = val;
        else if (key == "author") m.author = val;
        else if (key == "version") m.version = val;
        else if (key == "description") m.desc = val;
        else if (key == "homepageURL" || key == "homepage") m.homepage = val;
        else if (key == "updateUrl" || key == "updateURL") m.updateUrl = val;
        else if (key == "license") m.license = val;
    }
    return m;
}

std::vector<JsPluginManager::PluginMeta> JsPluginManager::plugins() const {
    std::lock_guard<ScriptMutex> lk(mutex_);
    return plugins_;
}

void JsPluginManager::buildCtxMsg(const Message& message, int privilege,
                                  JSValue& outCtx, JSValue& outMsg) {
    const std::string& platform = message.platform;
    const std::string& userId = message.senderId;
    const std::string nickname = message.senderName.empty() ? message.senderId : message.senderName;
    const bool isPrivate = message.type == MessageType::kPrivate;
    const std::string groupId = isPrivate ? std::string() : message.targetId;
    const std::string fullMsg = message.rawContent.empty() ? message.content : message.rawContent;
    const std::vector<std::string>& atList = message.atList;
    const std::string incomingCard = message.extra.is_object()
        ? message.extra.value("card", std::string()) : std::string();
    auto extraString = [&](const char* key) -> std::string {
        if (!message.extra.is_object() || !message.extra.contains(key)) return {};
        const auto& value = message.extra[key];
        if (value.is_string()) return value.get<std::string>();
        if (value.is_number_integer()) return std::to_string(value.get<int64_t>());
        if (value.is_number_unsigned()) return std::to_string(value.get<uint64_t>());
        return {};
    };
    const auto address = addressOf(message);
    const auto currentSelfId = message.selfId.empty() ? selfId_ : message.selfId;
    const auto sealSelf = address.self(currentSelfId);
    const auto sealUser = !currentSelfId.empty() && userId == currentSelfId ? sealSelf :
        address.id(messageField(message, "__identity_native_sender", userId), false);
    const auto sealGroup = isPrivate ? std::string() : address.id(messageField(message, "__identity_native_target", groupId), true);
    JSValue jctx = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, jctx, "_replyTarget", JS_NewString(ctx_, (isPrivate ? sealUser : sealGroup).c_str()));
    JSValue player = JS_NewObject(ctx_);
    // player.name 沿用 SealDice 语义：与骰娘回复里的称呼一致。player.card 才是群名片。
    // OneBot 入站 sender.card 是当前消息的权威值；成员缓存只作为合成消息的兜底。
    std::string groupCard = incomingCard;
    if (groupCard.empty() && cardNameResolver_ && !groupId.empty())
        groupCard = cardNameResolver_(platform, groupId, userId);
    std::string dispName = playerNameResolver_ ? playerNameResolver_(message) : std::string();
    if (dispName.empty()) dispName = groupCard.empty() ? nickname : groupCard;
    JS_SetPropertyStr(ctx_, player, "userId", JS_NewString(ctx_, sealUser.c_str()));
    JS_SetPropertyStr(ctx_, player, "publicId", JS_NewString(ctx_, messageField(message, "__identity_qualified_sender").c_str()));
    JS_SetPropertyStr(ctx_, player, "name",   JS_NewString(ctx_, dispName.c_str()));
    JS_SetPropertyStr(ctx_, player, "card",   JS_NewString(ctx_, groupCard.c_str()));
    // 海豹字段：玩家自动名片模板名。我们暂不跟踪，给定义空串避免插件读到 undefined
    // 再回传给 setPlayerGroupCard 把名片写成 "undefined"。
    JS_SetPropertyStr(ctx_, player, "autoSetNameTemplate", JS_NewString(ctx_, ""));
    JS_SetPropertyStr(ctx_, jctx, "player", player);
    // @ targets (for getCtxProxyFirst/AtPos → 代骰/代查).
    JSValue atArr = JS_NewArray(ctx_);
    JSValue atNames = JS_NewArray(ctx_);
    for (uint32_t i = 0; i < atList.size(); ++i) {
        JS_SetPropertyUint32(ctx_, atArr, i, JS_NewString(ctx_, mentionId(message, i).c_str()));
        if (mentionNameResolver_) {
            const auto name = mentionNameResolver_(message, atList[i]);
            JS_SetPropertyUint32(ctx_, atNames, i, JS_NewString(ctx_, name.c_str()));
        }
    }
    JS_SetPropertyStr(ctx_, jctx, "_at", atArr);
    JS_SetPropertyStr(ctx_, jctx, "_atNames", atNames);
    JSValue group = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, group, "groupId", JS_NewString(ctx_, sealGroup.c_str()));
    JS_SetPropertyStr(ctx_, group, "publicId", JS_NewString(ctx_, (isPrivate ? std::string() :
        messageField(message, "__identity_qualified_target")).c_str()));
    // Adapters use both API-style groupName and protocol-style group_name.
    std::string groupName = extraString("groupName");
    if (groupName.empty()) groupName = extraString("group_name");
    if (groupName.empty() && groupNameResolver_ && !groupId.empty())
        groupName = groupNameResolver_(platform, groupId, message.adapterId);
    std::string groupSystem;
    if (groupSystemResolver_ && !groupId.empty())
        groupSystem = groupSystemResolver_(platform, groupId, message.adapterId);
    if (groupSystem.empty()) groupSystem = "coc7";
    JS_SetPropertyStr(ctx_, group, "groupName", JS_NewString(ctx_, groupName.c_str()));
    JS_SetPropertyStr(ctx_, group, "system", JS_NewString(ctx_, groupSystem.c_str()));
    bool logOn = false; std::string logCurName;
    if (!groupId.empty() && logStateResolver_) {
        auto logState = logStateResolver_(message);
        logOn = logState.first; logCurName = std::move(logState.second);
    }
    JS_SetPropertyStr(ctx_, group, "logOn", JS_NewBool(ctx_, logOn));
    JS_SetPropertyStr(ctx_, group, "logCurName", JS_NewString(ctx_, logCurName.c_str()));
    JS_SetPropertyStr(ctx_, jctx, "group", group);
    JS_SetPropertyStr(ctx_, jctx, "isPrivate", JS_NewBool(ctx_, isPrivate));
    JS_SetPropertyStr(ctx_, jctx, "isCurGroupBotOn", JS_NewBool(ctx_, 1));
    JS_SetPropertyStr(ctx_, jctx, "privilegeLevel", JS_NewInt32(ctx_, privilege));
    JS_SetPropertyStr(ctx_, jctx, "commandHideFlag", JS_NewString(ctx_, ""));  // SealDice 字段，默认空
    JS_SetPropertyStr(ctx_, jctx, "delegateText", JS_NewString(ctx_, ""));
    JSValue endPoint = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, endPoint, "platform", JS_NewString(ctx_, address.endpointPlatform().c_str()));
    // 海豹 EndPointInfo 常用字段（插件读 endPoint.userId 判「是否 @ 骰子自己」等，缺则 undefined）。
    const std::string endpointId = message.adapterId.empty() ? platform : message.adapterId;
    JS_SetPropertyStr(ctx_, endPoint, "protocolType", JS_NewString(ctx_, address.protocol().c_str()));
    JS_SetPropertyStr(ctx_, endPoint, "_transport", JS_NewString(ctx_, platform.c_str()));
    JS_SetPropertyStr(ctx_, endPoint, "_bot", JS_NewString(ctx_, address.bot.c_str()));
    JS_SetPropertyStr(ctx_, endPoint, "_guild", JS_NewString(ctx_, address.guild.c_str()));
    JS_SetPropertyStr(ctx_, endPoint, "_channel", JS_NewString(ctx_, address.channel ? "1" : "0"));
    JS_SetPropertyStr(ctx_, endPoint, "id",       JS_NewString(ctx_, endpointId.c_str()));
    JS_SetPropertyStr(ctx_, endPoint, "userId",   JS_NewString(ctx_, sealSelf.c_str()));
    JS_SetPropertyStr(ctx_, endPoint, "nickname", JS_NewString(ctx_, selfNick_.c_str()));
    JS_SetPropertyStr(ctx_, endPoint, "state",    JS_NewInt32(ctx_, 1));
    JS_SetPropertyStr(ctx_, endPoint, "enable",   JS_NewBool(ctx_, 1));
    JS_SetPropertyStr(ctx_, jctx, "endPoint", endPoint);

    // SealDice SetTempVars compatibility. Store resolved values on the context
    // so seal.format(ctx, "{$t玩家_RAW}") is a pure lookup and never performs
    // adapter/database work while formatting.
    JSValue tempVars = JS_NewObject(ctx_);
    auto setTemp = [&](const char* key, const std::string& value) {
        JS_SetPropertyStr(ctx_, tempVars, key, JS_NewString(ctx_, value.c_str()));
    };
    auto setTempInt = [&](const char* key, int64_t value) {
        JS_SetPropertyStr(ctx_, tempVars, key, JS_NewInt64(ctx_, value));
    };
    setTemp("$t玩家", "<" + dispName + ">");
    setTemp("$t玩家_RAW", dispName);
    setTemp("$tQQ昵称", "<" + nickname + ">");
    setTemp("$t帐号昵称", "<" + nickname + ">");
    setTemp("$t账号昵称", "<" + nickname + ">");
    setTemp("$t帐号ID", sealUser);
    setTemp("$t账号ID", sealUser);
    setTemp("$tQQ", sealUser);
    std::array<int, 3> diceSides{0, 100, 100};
    if (diceSidesResolver_) diceSides = diceSidesResolver_(message);
    setTempInt("$t个人骰子面数", diceSides[0]);
    setTemp("$t骰子帐号", sealSelf);
    setTemp("$t骰子账号", sealSelf);
    setTemp("$t骰子昵称", selfNick_);
    setTemp("$t帐号ID_RAW", sealUser.substr(sealUser.find(':') + 1));
    setTemp("$t账号ID_RAW", sealUser.substr(sealUser.find(':') + 1));
    setTemp("$t平台", platform == "qq_official" ? "QQ-official" : address.name());

    const std::time_t now = std::time(nullptr);
    std::tm localNow{};
#ifdef _WIN32
    localtime_s(&localNow, &now);
#else
    localtime_r(&now, &localNow);
#endif
    const int64_t year = localNow.tm_year + 1900;
    const int64_t month = localNow.tm_mon + 1;
    const int64_t day = localNow.tm_mday;
    setTempInt("$tDate", year * 10000 + month * 100 + day);
    setTempInt("$tWeekday", localNow.tm_wday == 0 ? 7 : localNow.tm_wday);
    setTempInt("$tYear", year);
    setTempInt("$tMonth", month);
    setTempInt("$tDay", day);
    setTempInt("$tHour", localNow.tm_hour);
    setTempInt("$tMinute", localNow.tm_min);
    setTempInt("$tSecond", localNow.tm_sec);
    setTempInt("$tTimestamp", static_cast<int64_t>(now));
    const int64_t daySeed = (static_cast<int64_t>(now) + 8 * 60 * 60) / (24 * 60 * 60);
    const size_t rpHash = std::hash<std::string>{}(
        currentSelfId + "\n" + userId + "\n" + std::to_string(daySeed));
    setTempInt("$t人品", static_cast<int64_t>(rpHash % 100) + 1);

    if (!groupId.empty()) {
        setTemp("$t群号", sealGroup);
        setTemp("$t群名", groupName);
        setTemp("$t群号_RAW", sealGroup.substr(sealGroup.find(':') + 1));
    }
    setTempInt("$t群组骰子面数", diceSides[1]);
    setTempInt("$t当前骰子面数", diceSides[2]);
    setTemp("$t游戏模式", groupSystem);
    setTemp("$t规则模板", groupSystem);
    setTemp("$tSystem", groupSystem);
    setTemp("$t当前记录", logCurName);
    setTempInt("$t权限等级", privilege);
    setTempInt("$t日志开启", logOn ? 1 : 0);
    setTemp("$t消息类型", isPrivate ? "private" : "group");
    JS_SetPropertyStr(ctx_, jctx, "_tempVars", tempVars);

    JSValue jmsg = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, jmsg, "message", JS_NewString(ctx_, fullMsg.c_str()));
    JS_SetPropertyStr(ctx_, jmsg, "platform", JS_NewString(ctx_, address.name().c_str()));
    JS_SetPropertyStr(ctx_, jmsg, "messageType", JS_NewString(ctx_, isPrivate ? "private" : "group"));
    JS_SetPropertyStr(ctx_, jmsg, "groupId", JS_NewString(ctx_, sealGroup.c_str()));
    JS_SetPropertyStr(ctx_, jmsg, "rawId", JS_NewString(ctx_, message.id.c_str()));
    const std::string guildId = address.guildId();
    std::string channelId = extraString("channel_id");
    if (address.name() == "OpenQQCH") channelId = sealGroup;
    else if (channelId.empty() && message.type == MessageType::kChannel) channelId = messageField(message, "__identity_native_target", message.targetId);
    JS_SetPropertyStr(ctx_, jmsg, "guildId", JS_NewString(ctx_, guildId.c_str()));
    JS_SetPropertyStr(ctx_, jmsg, "channelId", JS_NewString(ctx_, channelId.c_str()));
    if (message.platform == "qq_official" && message.extra.is_object()) {
        json metadata = json::object();
        for (const char* field : {"message_type", "message_scene", "ark_data", "attachments", "message_reference_id"})
            if (message.extra.contains(field)) metadata[field] = message.extra[field];
        if (metadata.contains("message_scene") && metadata["message_scene"].is_object()
            && metadata["message_scene"].contains("ext") && metadata["message_scene"]["ext"].is_array()) {
            auto& fields = metadata["message_scene"]["ext"];
            fields.erase(std::remove_if(fields.begin(), fields.end(), [](const json& field) {
                return field.is_string() && field.get_ref<const std::string&>().rfind("auth_token=", 0) == 0;
            }), fields.end());
        }
        const auto source = metadata.dump();
        JS_SetPropertyStr(ctx_, jmsg, "qqOfficial", JS_ParseJSON(ctx_, source.c_str(), source.size(), "qq-official-message"));
    }
    JS_SetPropertyStr(ctx_, jmsg, "time", JS_NewInt64(ctx_, message.timestamp > 0
        ? message.timestamp : static_cast<int64_t>(std::time(nullptr))));
    // OneBot array messages are retained in extra.raw.message. Other adapters
    // may expose normalized segments/msg_elements directly.
    json segments = json::array();
    if (message.extra.is_object()) {
        if (message.extra.contains("segments") && message.extra["segments"].is_array())
            segments = message.extra["segments"];
        else if (message.extra.contains("raw") && message.extra["raw"].is_object()
                 && message.extra["raw"].contains("message")
                 && message.extra["raw"]["message"].is_array())
            segments = message.extra["raw"]["message"];
        else if (message.extra.contains("msg_elements") && message.extra["msg_elements"].is_array())
            segments = message.extra["msg_elements"];
    }
    const std::string segmentsJson = segments.dump();
    JSValue jsegments = JS_ParseJSON(ctx_, segmentsJson.c_str(), segmentsJson.size(), "<message.segment>");
    if (JS_IsException(jsegments)) {
        JSValue exc = JS_GetException(ctx_); JS_FreeValue(ctx_, exc);
        jsegments = JS_NewArray(ctx_);
    }
    JS_SetPropertyStr(ctx_, jmsg, "segment", jsegments);
    JSValue sender = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, sender, "userId", JS_NewString(ctx_, sealUser.c_str()));
    JS_SetPropertyStr(ctx_, sender, "nickname", JS_NewString(ctx_, nickname.c_str()));
    JS_SetPropertyStr(ctx_, sender, "card", JS_NewString(ctx_, groupCard.c_str()));   // 群名片
    JS_SetPropertyStr(ctx_, jmsg, "sender", sender);
    outCtx = jctx; outMsg = jmsg;
}
JSValue JsPluginManager::buildCmdArgs(const Message& message, const std::string& cmdLine,
                                      const std::string& command, const std::string& rest) {
    JSValue jargs = JS_NewObject(ctx_);
    JS_SetPropertyStr(ctx_, jargs, "command", JS_NewString(ctx_, command.c_str()));
    JS_SetPropertyStr(ctx_, jargs, "rawArgs", JS_NewString(ctx_, rest.c_str()));
    JS_SetPropertyStr(ctx_, jargs, "cleanArgs", JS_NewString(ctx_, rest.c_str()));
    const std::string rawText = !message.rawContent.empty() ? message.rawContent
                              : !message.content.empty() ? message.content : cmdLine;
    JS_SetPropertyStr(ctx_, jargs, "rawText", JS_NewString(ctx_, rawText.c_str()));

    int execTimes = 1;
    if (const size_t h = rest.find('#'); h != std::string::npos && h > 0 && h <= 3) {
        bool allDigit = true;
        for (size_t i = 0; i < h; ++i)
            if (!std::isdigit(static_cast<unsigned char>(rest[i]))) { allDigit = false; break; }
        if (allDigit) {
            const int n = std::atoi(rest.substr(0, h).c_str());
            if (n >= 1 && n <= 99) execTimes = n;
        }
    }
    JS_SetPropertyStr(ctx_, jargs, "specialExecuteTimes", JS_NewInt32(ctx_, execTimes));

    JSValue arr = JS_NewArray(ctx_);
    { std::istringstream iss(rest); std::string token; uint32_t i = 0;
      while (iss >> token) JS_SetPropertyUint32(ctx_, arr, i++, JS_NewString(ctx_, token.c_str())); }
    JS_SetPropertyStr(ctx_, jargs, "_args", JS_DupValue(ctx_, arr));
    JS_SetPropertyStr(ctx_, jargs, "args", arr);

    JSValue atArr = JS_NewArray(ctx_);
    for (uint32_t i = 0; i < message.atList.size(); ++i) {
        JSValue o = JS_NewObject(ctx_);
        JS_SetPropertyStr(ctx_, o, "userId", JS_NewString(ctx_, mentionId(message, i).c_str()));
        JS_SetPropertyUint32(ctx_, atArr, i, o);
    }
    JS_SetPropertyStr(ctx_, jargs, "at", atArr);

    JSValue kwArr = JS_NewArray(ctx_);
    { std::istringstream iss(rest); std::string token; uint32_t i = 0;
      while (iss >> token) {
          if (token.rfind("--", 0) != 0) continue;
          std::string body = token.substr(2), key = body, value; bool hasValue = false;
          if (const auto eq = body.find('='); eq != std::string::npos) {
              key = body.substr(0, eq); value = body.substr(eq + 1); hasValue = true;
          }
          if (key.empty()) continue;
          JSValue o = JS_NewObject(ctx_);
          JS_SetPropertyStr(ctx_, o, "name", JS_NewString(ctx_, key.c_str()));
          JS_SetPropertyStr(ctx_, o, "value", JS_NewString(ctx_, value.c_str()));
          JS_SetPropertyStr(ctx_, o, "valueExists", JS_NewBool(ctx_, hasValue));
          JS_SetPropertyUint32(ctx_, kwArr, i++, o);
      } }
    JS_SetPropertyStr(ctx_, jargs, "kwargs", kwArr);

    const std::string self = message.selfId.empty() ? selfId_ : message.selfId;
    const bool mentioned = !self.empty()
        && std::find(message.atList.begin(), message.atList.end(), self) != message.atList.end();
    const bool mentionedFirst = mentioned && !message.atList.empty() && message.atList.front() == self;
    JS_SetPropertyStr(ctx_, jargs, "amIBeMentioned", JS_NewBool(ctx_, mentioned));
    JS_SetPropertyStr(ctx_, jargs, "amIBeMentionedFirst", JS_NewBool(ctx_, mentionedFirst));
    JS_SetPropertyStr(ctx_, jargs, "getArgN", JS_NewCFunction(ctx_, jsCmdArgsGetArgN, "getArgN", 1));
    JS_SetPropertyStr(ctx_, jargs, "getRestArgsFrom", JS_NewCFunction(ctx_, jsCmdArgsGetRestArgsFrom, "getRestArgsFrom", 1));
    JS_SetPropertyStr(ctx_, jargs, "isArgEqual", JS_NewCFunction(ctx_, jsCmdArgsIsArgEqual, "isArgEqual", 1));
    JS_SetPropertyStr(ctx_, jargs, "chopPrefixToArgsWith", JS_NewCFunction(ctx_, jsChopPrefix, "chopPrefixToArgsWith", 1));
    JS_SetPropertyStr(ctx_, jargs, "eatPrefixWith", JS_NewCFunction(ctx_, jsEatPrefix, "eatPrefixWith", 1));
    JS_SetPropertyStr(ctx_, jargs, "getKwarg", JS_NewCFunction(ctx_, jsGetKwarg, "getKwarg", 1));
    JS_SetPropertyStr(ctx_, jargs, "getKwargs", JS_NewCFunction(ctx_, jsGetKwarg, "getKwargs", 1));
    return jargs;
}

void JsPluginManager::dispatchCommandHookLocked(const Message& message, JSValueConst jctx,
                                                 JSValueConst jmsg, JSValueConst jargs) {
    JSValueConst args[3] = { jctx, jmsg, jargs };
    const std::string groupId = message.type == MessageType::kPrivate ? std::string() : message.targetId;
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        if (groupGate_ && !groupId.empty() && !e.second.empty()
            && !groupGate_(message.platform, groupId, "js:" + e.second, message.adapterId)) continue;
        JSValue hook = JS_GetPropertyStr(ctx_, e.first, "onCommandReceived");
        if (JS_IsFunction(ctx_, hook)) {
            ProcessingScope logScope(loggingSource(e.second, "onCommandReceived"), message.content);
            JSValue result = JS_Call(ctx_, hook, e.first, 3, args);
            if (JS_IsException(result)) {
                pendingFailed_ = true;
                JSValue exc = JS_GetException(ctx_);
                logPluginFailure("执行 onCommandReceived 回调", jsErrorDetails(ctx_, exc));
                JS_FreeValue(ctx_, exc);
            }
            JS_FreeValue(ctx_, result);
            drainJobs();
        }
        JS_FreeValue(ctx_, hook);
    }
}

JsPluginManager::Result JsPluginManager::handleNonCommand(const std::string& platform, const std::string& userId,
                                                           const std::string& nickname, const std::string& groupId,
                                                           const std::string& groupCard, bool isPrivate, const std::string& fullText, int privilege,
                                                          const std::vector<std::string>& atList) {
    Message message;
    message.platform = platform; message.senderId = userId; message.senderName = nickname;
    message.targetId = isPrivate ? userId : groupId;
    message.type = isPrivate ? MessageType::kPrivate : MessageType::kGroup;
    message.content = fullText; message.rawContent = fullText; message.atList = atList;
    message.extra = json{{"card", groupCard}};
    return handleNonCommand(message, privilege);
}

JsPluginManager::Result JsPluginManager::dispatchMessageHook(
        const Message& message, int privilege, const char* hook) {
    Result res;
    std::lock_guard<ScriptMutex> lk(mutex_);
    DirectoryRefresh refresh{*this};
    if (!ctx_ || exts_.empty()) return res;
    JS_UpdateStackTop(rt_);
    JSValue jctx, jmsg;
    buildCtxMsg(message, privilege, jctx, jmsg);
    pendingReply_.clear(); pendingSources_.clear(); pendingFailed_ = false;
    sideEffectReply_ = false;
    capturing_ = true;
    JSValueConst args[2] = { jctx, jmsg };
    const std::string groupId = message.type == MessageType::kPrivate ? std::string() : message.targetId;
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        if (groupGate_ && !groupId.empty() && !e.second.empty()
            && !groupGate_(message.platform, groupId, "js:" + e.second, message.adapterId)) continue;
        JSValue fn = JS_GetPropertyStr(ctx_, e.first, hook);
        if (JS_IsFunction(ctx_, fn)) {
            ProcessingScope logScope(loggingSource(e.second, hook), message.content);
            JSValue r = JS_Call(ctx_, fn, e.first, 2, args);
            if (JS_IsException(r)) {
                pendingFailed_ = true;
                JSValue exc = JS_GetException(ctx_);
                logPluginFailure("执行 " + std::string(hook) + " 回调", jsErrorDetails(ctx_, exc));
                JS_FreeValue(ctx_, exc);
            }
            JS_FreeValue(ctx_, r);
            drainJobs();
        }
        JS_FreeValue(ctx_, fn);
    }
    drainJobs();
    capturing_ = false;
    res.reply = pendingReply_; res.sources = pendingSources_; res.failed = pendingFailed_;
    res.matched = !pendingReply_.empty() || sideEffectReply_;
    JS_FreeValue(ctx_, jctx); JS_FreeValue(ctx_, jmsg);
    return res;
}

JsPluginManager::Result JsPluginManager::handleNonCommand(const Message& message, int privilege) {
    return dispatchMessageHook(message, privilege, "onNotCommandReceived");
}

JsPluginManager::Result JsPluginManager::handleMessageReceived(const Message& message, int privilege) {
    return dispatchMessageHook(message, privilege, "onMessageReceived");
}

void JsPluginManager::handleMessageSend(const Message& contextMessage,
                                        const Message& sentMessage,
                                        const std::string& flag, int privilege) {
    std::lock_guard<ScriptMutex> lk(mutex_);
    DirectoryRefresh refresh{*this};
    if (!ctx_ || exts_.empty()) return;
    JS_UpdateStackTop(rt_);

    JSValue jctx, unusedIncoming;
    buildCtxMsg(contextMessage, privilege, jctx, unusedIncoming);
    JS_FreeValue(ctx_, unusedIncoming);
    JSValue unusedOutgoingCtx, jmsg;
    buildCtxMsg(sentMessage, privilege, unusedOutgoingCtx, jmsg);
    JS_FreeValue(ctx_, unusedOutgoingCtx);
    JSValue jflag = JS_NewString(ctx_, flag.c_str());
    JSValueConst args[3] = {jctx, jmsg, jflag};

    pendingReply_.clear(); pendingSources_.clear(); pendingFailed_ = false;
    sideEffectReply_ = false;
    const bool previousCapture = capturing_;
    // onMessageSend is observational and runs after delivery. Replies made by
    // the hook are new outbound messages, not part of the completed reply.
    capturing_ = false;
    const std::string groupId = sentMessage.type == MessageType::kPrivate
        ? std::string() : sentMessage.targetId;
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        if (groupGate_ && !groupId.empty() && !e.second.empty()
            && !groupGate_(sentMessage.platform, groupId, "js:" + e.second, sentMessage.adapterId)) continue;
        JSValue fn = JS_GetPropertyStr(ctx_, e.first, "onMessageSend");
        if (JS_IsFunction(ctx_, fn)) {
            ProcessingScope logScope(loggingSource(e.second, "onMessageSend"), "发送消息钩子");
            JSValue rv = JS_Call(ctx_, fn, e.first, 3, args);
            if (JS_IsException(rv)) {
                JSValue exc = JS_GetException(ctx_);
                logPluginFailure("执行 onMessageSend 回调", jsErrorDetails(ctx_, exc));
                JS_FreeValue(ctx_, exc);
            }
            JS_FreeValue(ctx_, rv);
            drainJobs();
        }
        JS_FreeValue(ctx_, fn);
    }
    drainJobs();
    capturing_ = previousCapture;
    JS_FreeValue(ctx_, jflag); JS_FreeValue(ctx_, jctx); JS_FreeValue(ctx_, jmsg);
}
JsPluginManager::Result JsPluginManager::handleCommandReceived(
        const Message& message, const std::string& cmdLine, int privilege) {
    Result res;
    std::string line = cmdLine;
    line.erase(0, line.find_first_not_of(" \t"));
    const size_t split = line.find_first_of(" \t");
    const std::string command = split == std::string::npos ? line : line.substr(0, split);
    const std::string rest = split == std::string::npos ? std::string() : line.substr(split + 1);
    if (command.empty()) return res;

    std::lock_guard<ScriptMutex> lk(mutex_);
    DirectoryRefresh refresh{*this};
    if (!ctx_ || exts_.empty()) return res;
    JS_UpdateStackTop(rt_);
    JSValue jctx, jmsg;
    buildCtxMsg(message, privilege, jctx, jmsg);
    JSValue jargs = buildCmdArgs(message, cmdLine, command, rest);
    pendingReply_.clear(); pendingSources_.clear(); pendingFailed_ = false;
    sideEffectReply_ = false;
    capturing_ = true;
    dispatchCommandHookLocked(message, jctx, jmsg, jargs);
    drainJobs();
    capturing_ = false;
    res.reply = pendingReply_; res.sources = pendingSources_; res.failed = pendingFailed_;
    res.matched = !pendingReply_.empty() || sideEffectReply_;
    JS_FreeValue(ctx_, jctx);
    JS_FreeValue(ctx_, jmsg);
    JS_FreeValue(ctx_, jargs);
    return res;
}
void JsPluginManager::submitFriendRequest(const std::string& adapterId, const std::string& platform,
                                          const std::string& flag, bool approve, const std::string& reason) {
    ProcessingScope logScope(loggingContextForCall());
    if (approve) {
        DICE_LOG_WARN_M("JS 插件", "dicenext.setFriendAddRequest 只能否决好友申请，已忽略同意。");
        return;
    }
    friendRequestRejected_.store(true);
    lastFriendRequestReason_ = reason;
    if (friendRequest_) friendRequest_(adapterId, platform, flag, reason);
}

void JsPluginManager::handleEvent(const BotEvent& event, int privilege) {
    requestDecisionTaken_.store(false);
    lastGroupRequestApproved_.store(false);
    lastGroupRequestReason_.clear();
    friendRequestRejected_.store(false);
    lastFriendRequestReason_.clear();

    const auto extraId = [&](const char* key) -> std::string {
        if (!event.extra.is_object() || !event.extra.contains(key)) return {};
        const auto& v = event.extra[key];
        if (v.is_string()) return v.get<std::string>();
        if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
        if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
        return {};
    };
    const auto extraInt = [&](const char* key) -> int64_t {
        if (!event.extra.is_object() || !event.extra.contains(key)) return 0;
        const auto& v = event.extra[key];
        if (v.is_number_integer()) return v.get<int64_t>();
        if (v.is_number_unsigned()) return static_cast<int64_t>(v.get<uint64_t>());
        if (v.is_string()) {
            try { return std::stoll(v.get<std::string>()); } catch (...) {}
        }
        return 0;
    };
    const auto isKick = [&]() {
        return event.subType == "kick" || event.subType == "kick_me" || event.subType == "removed";
    };

    Message message;
    message.platform = event.platform;
    message.adapterId = event.adapterId;
    message.selfId = event.selfId;
    message.timestamp = event.timestamp;
    message.extra = event.extra.is_object() ? event.extra : json::object();
    message.targetId = event.groupId.empty() ? event.userId : event.groupId;
    message.type = event.groupId.empty() ? MessageType::kPrivate : MessageType::kGroup;

    enum class EventArgKind { Message, Poke, Leave, Request, Notice, Official };
    struct EventHook { const char* name; EventArgKind kind; };
    std::vector<EventHook> hooks;

    switch (event.type) {
    case EventType::kGroupIncrease:
        if (event.userId == event.selfId) {
            message.senderId = event.operatorId.empty() ? event.userId : event.operatorId;
            hooks.push_back({extraId("guild_id").empty() ? "onGroupJoined" : "onGuildJoined", EventArgKind::Message});
        } else {
            message.senderId = event.userId;
            hooks.push_back({"onGroupMemberJoined", EventArgKind::Message});
        }
        break;
    case EventType::kFriendAdd:
        message.senderId = event.userId;
        hooks.push_back({"onBecomeFriend", EventArgKind::Message});
        break;
    case EventType::kGroupRecall:
        message.senderId = event.userId.empty() ? event.operatorId : event.userId;
        message.id = extraId("message_id");
        hooks.push_back({"onMessageDeleted", EventArgKind::Message});
        break;
    case EventType::kFriendRecall:
        message.senderId = event.userId.empty() ? event.operatorId : event.userId;
        message.id = extraId("message_id");
        hooks.push_back({"onFriendRecall", EventArgKind::Notice});
        hooks.push_back({"onMessageDeleted", EventArgKind::Message});
        break;
    case EventType::kPoke:
        message.senderId = event.operatorId.empty() ? event.userId : event.operatorId;
        hooks.push_back({"onPoke", EventArgKind::Poke});
        break;
    case EventType::kGroupDecrease:
        message.senderId = event.operatorId.empty() ? event.userId : event.operatorId;
        hooks.push_back({"onGroupLeave", EventArgKind::Leave});
        if (isKick()) hooks.push_back({"onGroupKicked", EventArgKind::Notice});
        break;
    case EventType::kGroupRequest:
        message.senderId = event.userId;
        hooks.push_back({"onGroupRequest", EventArgKind::Request});
        break;
    case EventType::kFriendRequest:
        message.senderId = event.userId;
        hooks.push_back({"onFriendRequest", EventArgKind::Request});
        break;
    case EventType::kGroupUpload:
        message.senderId = event.userId;
        hooks.push_back({"onGroupUpload", EventArgKind::Notice});
        break;
    case EventType::kGroupBan:
        message.senderId = event.userId.empty() ? event.operatorId : event.userId;
        hooks.push_back({"onGroupBan", EventArgKind::Notice});
        break;
    case EventType::kGroupAdmin:
        message.senderId = event.userId.empty() ? event.operatorId : event.userId;
        hooks.push_back({"onGroupAdmin", EventArgKind::Notice});
        break;
    case EventType::kGroupTitle:
        message.senderId = event.userId;
        hooks.push_back({"onGroupTitle", EventArgKind::Notice});
        break;
    case EventType::kGroupHonor:
        message.senderId = event.userId;
        hooks.push_back({"onGroupHonor", EventArgKind::Notice});
        break;
    case EventType::kEssence:
        message.senderId = event.userId.empty() ? event.operatorId : event.userId;
        message.id = extraId("message_id");
        hooks.push_back({"onGroupEssence", EventArgKind::Notice});
        break;
    case EventType::kGroupHistory:
        return;
    default:
        if (event.platform != "qq_official") return;
        message.senderId = event.userId.empty() ? event.operatorId : event.userId;
        hooks.push_back({event.subType == "interaction" ? "onQQInteraction"
            : event.subType == "subscription_status" ? "onQQSubscriptionStatus"
            : "onQQOfficialEvent", EventArgKind::Official});
        if (!extraId("channel_id").empty()) { message.type = MessageType::kChannel; message.targetId = extraId("channel_id"); }
        break;
    }

    const auto address = addressOf(message);
    const auto nativeUser = messageField(message, "__identity_native_sender", event.userId);
    const auto nativeOperator = messageField(message, "__identity_native_operator", event.operatorId);
    const auto eventUser = !event.selfId.empty() && event.userId == event.selfId ? address.self(event.selfId) : address.id(nativeUser, false);
    const auto eventOperator = !event.selfId.empty() && event.operatorId == event.selfId ? address.self(event.selfId) : address.id(nativeOperator, false);
    const auto eventGroup = address.id(messageField(message, "__identity_native_target", event.groupId), true);
    if (!event.operatorId.empty() && message.senderId == event.operatorId)
        message.extra["__identity_native_sender"] = nativeOperator;
    if (event.platform == "qq_official") {
        if (message.senderId == event.operatorId) message.senderName = extraId("operator_name");
        if (message.senderName.empty() && message.senderId == event.userId) message.senderName = extraId("user_name");
    }
    std::lock_guard<ScriptMutex> lk(mutex_);
    DirectoryRefresh refresh{*this};
    if (!ctx_ || exts_.empty()) return;
    JS_UpdateStackTop(rt_);
    JSValue jctx, jmsg;
    buildCtxMsg(message, privilege, jctx, jmsg);

    auto setStr = [&](JSValue obj, const char* key, const std::string& value) {
        JS_SetPropertyStr(ctx_, obj, key, JS_NewString(ctx_, value.c_str()));
    };
    auto makeNotice = [&]() {
        JSValue o = JS_NewObject(ctx_);
        setStr(o, "groupId", eventGroup);
        setStr(o, "userId", eventUser);
        setStr(o, "operatorId", eventOperator);
        setStr(o, "selfId", address.self(event.selfId));
        setStr(o, "subType", event.subType);
        setStr(o, "platform", address.name());
        setStr(o, "adapterId", event.adapterId);
        setStr(o, "flag", event.flag);
        setStr(o, "comment", event.comment);
        JS_SetPropertyStr(ctx_, o, "isSelf", JS_NewBool(ctx_, !event.selfId.empty() && event.userId == event.selfId));
        const std::string messageId = extraId("message_id");
        if (!messageId.empty()) setStr(o, "messageId", messageId);
        if (event.type == EventType::kGroupBan) {
            JS_SetPropertyStr(ctx_, o, "duration", JS_NewInt64(ctx_, extraInt("duration")));
            const bool whole = eventUser == "0" || event.subType == "whole_ban" || event.subType == "whole_lift_ban";
            JS_SetPropertyStr(ctx_, o, "isWhole", JS_NewBool(ctx_, whole));
        }
        if (event.type == EventType::kGroupTitle) setStr(o, "title", extraId("title"));
        if (event.type == EventType::kGroupHonor) setStr(o, "honorType", extraId("honor_type"));
        if (event.type == EventType::kGroupUpload) {
            json f = event.extra.contains("file") && event.extra["file"].is_object()
                ? event.extra["file"] : json::object();
            JSValue file = JS_NewObject(ctx_);
            const auto field = [&](const char* key) -> std::string {
                if (!f.contains(key)) return {};
                const auto& v = f[key];
                if (v.is_string()) return v.get<std::string>();
                if (v.is_number_integer()) return std::to_string(v.get<int64_t>());
                if (v.is_number_unsigned()) return std::to_string(v.get<uint64_t>());
                return {};
            };
            setStr(file, "id", field("id"));
            setStr(file, "name", field("name"));
            setStr(file, "size", field("size"));
            setStr(file, "busid", field("busid"));
            JS_SetPropertyStr(ctx_, o, "file", file);
        }
        return o;
    };
    auto makeHookArg = [&](EventArgKind kind) -> JSValue {
        if (kind == EventArgKind::Official) {
            auto payload = event.extra.is_object() ? event.extra : json::object();
            payload["groupId"] = eventGroup; payload["userId"] = eventUser; payload["operatorId"] = eventOperator;
            payload["platform"] = address.name(); payload["adapterId"] = event.adapterId; payload["timestamp"] = event.timestamp;
            const auto source = payload.dump();
            return JS_ParseJSON(ctx_, source.c_str(), source.size(), "qq-official-event");
        }
        if (kind == EventArgKind::Poke) {
            JSValue o = JS_NewObject(ctx_);
            setStr(o, "groupId", eventGroup);
            const std::string senderId = eventOperator.empty() ? eventUser : eventOperator;
            setStr(o, "senderId", senderId);
            setStr(o, "targetId", eventUser);
            JS_SetPropertyStr(ctx_, o, "isPrivate", JS_NewBool(ctx_, eventGroup.empty()));
            return o;
        }
        if (kind == EventArgKind::Leave) {
            JSValue o = JS_NewObject(ctx_);
            setStr(o, "groupId", eventGroup);
            setStr(o, "userId", eventUser);
            setStr(o, "operatorId", eventOperator);
            setStr(o, "subType", event.subType);
            return o;
        }
        if (kind == EventArgKind::Request) {
            JSValue o = JS_NewObject(ctx_);
            setStr(o, "groupId", eventGroup);
            setStr(o, "userId", eventUser);
            setStr(o, "operatorId", eventOperator);
            setStr(o, "flag", event.flag);
            setStr(o, "subType", event.subType);
            setStr(o, "comment", event.comment);
            setStr(o, "platform", address.name());
            setStr(o, "adapterId", event.adapterId);
            return o;
        }
        if (kind == EventArgKind::Notice) return makeNotice();
        return JS_DupValue(ctx_, jmsg);
    };

    // Event hooks are outside a command turn. replyToSender therefore routes
    // immediately through the injected adapter sender, matching SealDice.
    const bool previousCapture = capturing_;
    capturing_ = false;
    for (const auto& planned : hooks) {
        JSValue hookArg = makeHookArg(planned.kind);
        JSValueConst args[3] = { jctx, hookArg, jmsg };
        const int argc = planned.kind == EventArgKind::Official ? 3 : 2;
        for (auto& e : exts_) {
            if (suspendedFiles_.count(e.second)) continue;
            ScriptFaultScope fault(suspendedFiles_, e.second);
            if (groupGate_ && !event.groupId.empty() && !e.second.empty()
                && !groupGate_(event.platform, event.groupId, "js:" + e.second, event.adapterId)) continue;
            JSValue fn = JS_GetPropertyStr(ctx_, e.first, planned.name);
            if (JS_IsFunction(ctx_, fn)) {
                ProcessingScope logScope(loggingSource(e.second, planned.name),
                                         "平台事件：" + std::string(planned.name));
                JSValue rv = JS_Call(ctx_, fn, e.first, argc, args);
                if (JS_IsException(rv)) {
                    JSValue exc = JS_GetException(ctx_);
                    logPluginFailure("执行 " + std::string(planned.name) + " 回调", jsErrorDetails(ctx_, exc));
                    JS_FreeValue(ctx_, exc);
                }
                JS_FreeValue(ctx_, rv);
                drainJobs();
            }
            JS_FreeValue(ctx_, fn);
        }
        JS_FreeValue(ctx_, hookArg);
    }
    drainJobs();
    capturing_ = previousCapture;
    JS_FreeValue(ctx_, jctx);
    JS_FreeValue(ctx_, jmsg);
}

JsPluginManager::Result JsPluginManager::handle(const std::string& platform, const std::string& userId,
                                                 const std::string& nickname, const std::string& groupId,
                                                 const std::string& groupCard, bool isPrivate, const std::string& cmdLine, int privilege,
                                                const std::vector<std::string>& atList) {
    Message message;
    message.platform = platform; message.senderId = userId; message.senderName = nickname;
    message.targetId = isPrivate ? userId : groupId;
    message.type = isPrivate ? MessageType::kPrivate : MessageType::kGroup;
    message.content = cmdLine; message.rawContent = cmdLine; message.atList = atList;
    message.extra = json{{"card", groupCard}};
    return handle(message, cmdLine, privilege);
}

JsPluginManager::Result JsPluginManager::handle(const Message& message,
                                                 const std::string& cmdLine, int privilege) {
    const std::string& platform = message.platform;
    const std::string groupId = message.type == MessageType::kPrivate ? std::string() : message.targetId;
    Result res;
    std::lock_guard<ScriptMutex> lk(mutex_);
    DirectoryRefresh refresh{*this};
    if (!ctx_) return res;
    // Re-baseline the stack-overflow check for THIS thread — live messages run on
    // the adapter thread, not the thread that created the runtime; without this
    // quickjs mis-measures depth and every call throws "Maximum call stack size
    // exceeded", breaking all plugins.
    JS_UpdateStackTop(rt_);

    std::string line = cmdLine;
    line.erase(0, line.find_first_not_of(" \t"));
    size_t sp = line.find_first_of(" \t");
    std::string word = (sp == std::string::npos) ? line : line.substr(0, sp);
    std::string rest = (sp == std::string::npos) ? "" : line.substr(sp + 1);
    if (word.empty()) return res;

    // 实时在所有已注册 ext 的 cmdMap 里找指令名。
    JSValue cmd = JS_UNDEFINED;
    std::string commandFile;
    std::string matchedWord = word;
    for (auto& e : exts_) {
        if (suspendedFiles_.count(e.second)) continue;
        ScriptFaultScope fault(suspendedFiles_, e.second);
        // 插件分群启停（地基）：该源文件在本群被禁用 → 跳过其全部指令。
        if (groupGate_ && !groupId.empty() && !e.second.empty()
            && !groupGate_(platform, groupId, "js:" + e.second, message.adapterId)) continue;
        JSValue cmdMap = JS_GetPropertyStr(ctx_, e.first, "cmdMap");
        if (JS_IsObject(cmdMap)) {
            JSValue c = JS_GetPropertyStr(ctx_, cmdMap, word.c_str());
            if (JS_IsObject(c)) { cmd = c; commandFile = e.second; JS_FreeValue(ctx_, cmdMap); break; }
            JS_FreeValue(ctx_, c);
            // Some legacy plugins register cmd.name as `.foo` rather than the
            // API's normal `foo`. CommandRouter has already consumed the
            // configured prefix, so accept the legacy spelling here and map it
            // to any owner-selected prefix (for example `>foo`).
            for (const std::string& legacy : {"." + word, "。" + word, "!" + word, "！" + word}) {
                c = JS_GetPropertyStr(ctx_, cmdMap, legacy.c_str());
                if (JS_IsObject(c)) { cmd = c; matchedWord = legacy; break; }
                JS_FreeValue(ctx_, c);
            }
            if (JS_IsObject(cmd)) { commandFile = e.second; JS_FreeValue(ctx_, cmdMap); break; }
        }
        JS_FreeValue(ctx_, cmdMap);
    }
    if (!JS_IsObject(cmd)) {
        JSValue jctx, jmsg;
        buildCtxMsg(message, privilege, jctx, jmsg);
        JSValue jargs = buildCmdArgs(message, cmdLine, matchedWord, rest);
        pendingReply_.clear(); pendingSources_.clear(); pendingFailed_ = false;
        sideEffectReply_ = false;
        capturing_ = true;
        dispatchCommandHookLocked(message, jctx, jmsg, jargs);
        drainJobs();
        capturing_ = false;
        res.reply = pendingReply_; res.sources = pendingSources_; res.failed = pendingFailed_;
        res.matched = !pendingReply_.empty() || sideEffectReply_;
        JS_FreeValue(ctx_, jctx);
        JS_FreeValue(ctx_, jmsg);
        JS_FreeValue(ctx_, jargs);
        return res;
    }

    ScriptFaultScope commandFault(suspendedFiles_, commandFile);
    const auto commandSource = loggingSource(commandFile, word);
    ProcessingScope commandLogScope(commandSource, message.content);
    JSValue solve = JS_GetPropertyStr(ctx_, cmd, "solve");

    JSValue jctx, jmsg;
    buildCtxMsg(message, privilege, jctx, jmsg);

    JSValue jargs = buildCmdArgs(message, cmdLine, matchedWord, rest);
    pendingReply_.clear(); pendingSources_.clear(); pendingFailed_ = false;
    sideEffectReply_ = false;
    JSValueConst callArgs[3] = { jctx, jmsg, jargs };
    capturing_ = true;   // solve and post-command hook replies belong to this turn
    JSValue rv = JS_UNDEFINED;
    if (JS_IsFunction(ctx_, solve)) {
        rv = JS_Call(ctx_, solve, cmd, 3, callArgs);
        if (JS_IsException(rv)) {
            pendingFailed_ = true;
            JSValue exc = JS_GetException(ctx_);
            logPluginFailure("执行指令「" + word + "」", jsErrorDetails(ctx_, exc));
            JS_FreeValue(ctx_, exc);
        } else if (JS_IsObject(rv)) {
            JSValue sh = JS_GetPropertyStr(ctx_, rv, "showHelp");
            if (JS_ToBool(ctx_, sh)) {
                std::string help = getStrProp(ctx_, cmd, "help");
                if (!help.empty()) appendReply(help);
            }
            JS_FreeValue(ctx_, sh);
        }

        // Complete async solve() before the post-command hook, matching SealDice.
        drainJobs();
    }
    dispatchCommandHookLocked(message, jctx, jmsg, jargs);
    drainJobs();
    capturing_ = false;

    res.matched = true;
    if (logRejectedPromise(ctx_, rv, "插件指令")) pendingFailed_ = true;
    res.pending = JS_PromiseState(ctx_, rv) == JS_PROMISE_PENDING;
    res.reply = pendingReply_; res.sources = pendingSources_; res.failed = pendingFailed_;
    if (!JS_IsException(rv) && !res.failed && !ScriptExecution::expired() && res.reply.empty())
        logProcessingResult(commandSource, JS_PromiseState(ctx_, rv) == JS_PROMISE_PENDING
            ? "已进入异步等待，当前尚未返回文本回复" : sideEffectReply_
            ? "指令执行完成，已发起独立发送，没有附加文本回复" : "指令执行完成，没有返回文本回复", message.content);

    JS_FreeValue(ctx_, rv);
    JS_FreeValue(ctx_, jctx); JS_FreeValue(ctx_, jmsg); JS_FreeValue(ctx_, jargs);
    JS_FreeValue(ctx_, solve); JS_FreeValue(ctx_, cmd);
    return res;
}

} // namespace dice
