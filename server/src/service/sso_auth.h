#pragma once
// ─── 管理后台第三方登录（OpenID Connect）────────────────────────
// 两类登录来源：
// - 骰子之间（BDC）：用任一适配器配置的骰娘 Key 向账号站登记回调地址；账号站给出
//   验证过的真实 QQ，后台按本地骰主名单与信任等级决定能否进入（骰主=完整权限，
//   管理员=受限权限，其余拒绝）。
// - 自定义 OIDC 提供方：骰主手工填写发行方与客户端；只有骰主在后台里亲自绑定过的
//   第三方身份可以登录，登录后为完整权限。
// 第三方登录的会话固定一天有效，不向提供方回查；本地口令登录始终保留作应急入口。

#include "../config/config_manager.h"
#include "http_auth_path.h"

#include <drogon/HttpClient.h>
#include <trantor/net/EventLoopThread.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <ctime>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace dice::sso {

using json = nlohmann::json;

inline constexpr const char* kBdcIssuer = "https://account.dice.zone";
inline constexpr const char* kCallbackPath = "/api/auth/sso/callback";
inline constexpr const char* kStateCookie = "dn_sso_state";
inline constexpr int kSessionSeconds = 24 * 3600;
inline constexpr int kFlowSeconds = 600;
inline constexpr int kAppCodeSeconds = 60;
inline constexpr int kTrustAdmin = 4;
inline constexpr int kTrustMaster = 256;

enum class Role { None, Admin, Full };

inline const char* roleName(Role role) {
    return role == Role::Full ? "full" : role == Role::Admin ? "admin" : "none";
}

/// 由本地有效信任等级得出后台权限：骰主完整，管理员（≥4）受限，其余不可进入。
inline Role roleForTrust(int trust) {
    if (trust >= kTrustMaster) return Role::Full;
    if (trust >= kTrustAdmin) return Role::Admin;
    return Role::None;
}

/// 账号站的注册邮箱是验证过的 QQ 邮箱：前缀即真实 QQ 号。其他邮箱一律不认。
inline std::string qqFromUserinfo(const json& info) {
    if (!info.is_object() || !info.value("email_verified", false)) return {};
    std::string email = info.value("email", std::string());
    std::transform(email.begin(), email.end(), email.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    const std::string suffix = "@qq.com";
    if (email.size() <= suffix.size() || email.compare(email.size() - suffix.size(), suffix.size(), suffix) != 0) return {};
    const std::string qq = email.substr(0, email.size() - suffix.size());
    if (qq.size() < 5 || qq.size() > 12 || qq.front() == '0') return {};
    if (!std::all_of(qq.begin(), qq.end(), [](unsigned char c) { return std::isdigit(c); })) return {};
    return qq;
}

inline std::string base64url(const unsigned char* data, size_t size) {
    static const char* alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
    std::string out;
    size_t i = 0;
    for (; i + 2 < size; i += 3) {
        const unsigned value = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
        out += alphabet[(value >> 18) & 63]; out += alphabet[(value >> 12) & 63];
        out += alphabet[(value >> 6) & 63]; out += alphabet[value & 63];
    }
    if (i + 1 == size) {
        const unsigned value = data[i] << 16;
        out += alphabet[(value >> 18) & 63]; out += alphabet[(value >> 12) & 63];
    } else if (i + 2 == size) {
        const unsigned value = (data[i] << 16) | (data[i + 1] << 8);
        out += alphabet[(value >> 18) & 63]; out += alphabet[(value >> 12) & 63]; out += alphabet[(value >> 6) & 63];
    }
    return out;
}

inline std::string randomUrlToken(size_t bytes = 32) {
    std::vector<unsigned char> buffer(bytes);
    if (RAND_bytes(buffer.data(), static_cast<int>(buffer.size())) != 1) return {};
    return base64url(buffer.data(), buffer.size());
}

/// PKCE S256：BASE64URL(SHA256(verifier))。
inline std::string pkceChallenge(const std::string& verifier) {
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int size = 0;
    if (EVP_Digest(verifier.data(), verifier.size(), digest, &size, EVP_sha256(), nullptr) != 1) return {};
    return base64url(digest, size);
}

inline std::string urlEncode(const std::string& value) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : value) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out += static_cast<char>(c);
        else { out += '%'; out += hex[c >> 4]; out += hex[c & 15]; }
    }
    return out;
}

struct UrlParts { std::string origin, pathQuery; };

/// 只接受 https://host[:port][/path][?query]，不带用户名、口令与片段。
inline std::optional<UrlParts> splitHttpsUrl(const std::string& url) {
    const std::string scheme = "https://";
    if (url.size() <= scheme.size() || url.size() > 1000 || url.compare(0, scheme.size(), scheme) != 0) return std::nullopt;
    if (std::any_of(url.begin(), url.end(), [](unsigned char c) { return c <= 32 || c == 127; })) return std::nullopt;
    if (url.find('#') != std::string::npos) return std::nullopt;
    const auto slash = url.find_first_of("/?", scheme.size());
    const std::string authority = url.substr(scheme.size(), slash == std::string::npos ? std::string::npos : slash - scheme.size());
    if (authority.empty() || authority.find('@') != std::string::npos) return std::nullopt;
    std::string pathQuery = slash == std::string::npos ? "/" : url.substr(slash);
    if (!pathQuery.empty() && pathQuery.front() == '?') pathQuery = "/" + pathQuery;
    return UrlParts{scheme + authority, pathQuery};
}

/// 浏览器所在的后台地址（含反代前缀，例如 https://pub.dice.zone/myname）。
inline std::optional<std::string> normalizeBase(std::string base) {
    while (!base.empty() && base.back() == '/') base.pop_back();
    const auto parts = splitHttpsUrl(base);
    if (!parts || parts->pathQuery.find('?') != std::string::npos) return std::nullopt;
    return base;
}

inline std::string callbackFor(const std::string& base) { return base + kCallbackPath; }

/// 受限管理员（信任等级 ≥4 的非骰主）能做的事按白名单放行，其余一律拒绝：
/// - 写操作只放行日常管理：群、玩家（另按信任等级核对）、牌堆、自定义回复、因果规则与计数、
///   定时任务、黑名单、广播、日志与团务、帮助文件、人格文案、回复模板、素材上传，以及掷骰、
///   指令测试（发送者固定为本人）与规则试算。骰主名单、口令、系统设置、适配器、第三方登录、
///   插件与规则包、旧版迁移导入、备份，以及今后新增的接口，默认都不能写。
/// - 读操作默认放行（响应统一脱敏），但插件列表与配置、Lua 模组列表、规则包文件内容由插件
///   自行决定，可能直接存放密钥，脱敏无法识别，因此不允许读取；备份下载同理。
inline bool blockedForRestrictedAdmin(const std::string& method, const std::string& rawPath) {
    const auto path = authRoutePath(rawPath);
    auto under = [&](const char* prefix) {
        const std::string p(prefix);
        return path == p || path.rfind(p + "/", 0) == 0;
    };
    if (method == "GET" || method == "HEAD") {
        for (const char* prefix : {"/api/plugins/js", "/api/mod/lua", "/api/rules/file",
                                   "/api/feedback", "/api/backup/download", "/api/backup/export", "/api/system/mcp"})
            if (under(prefix)) return true;
        return false;
    }
    // 玩家的 Lua 变量里 trust 键直接对应信任等级；「仅白名单」是审批策略开关。
    if (path.rfind("/api/players/", 0) == 0 && path.size() > 7 && path.compare(path.size() - 7, 7, "/luavar") == 0) return true;
    if (path == "/api/banlist/whitelist-only") return true;
    for (const char* prefix : {"/api/groups", "/api/players", "/api/decks", "/api/replies", "/api/causal",
                               "/api/counters", "/api/schedules", "/api/banlist", "/api/broadcast", "/api/logs",
                               "/api/game-sessions", "/api/help/file", "/api/personas", "/api/templates",
                               "/api/assets/upload", "/api/dice/roll", "/api/test/message", "/api/rules/test",
                               "/api/auth/logout"})
        if (under(prefix)) return false;
    return true;
}

/// 受限管理员看到的响应里要遮住的字段（不分大小写，按完整字段名匹配，避免误伤
/// max_tokens、keywords、token_tail 这类普通字段）。
inline bool sensitiveField(std::string key) {
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static const char* names[] = {
        "token", "access_token", "accesstoken", "refresh_token", "refreshtoken", "secret", "client_secret",
        "clientsecret", "app_secret", "appsecret", "registration_secret", "api_key", "apikey", "heart_api_key",
        "heartapikey", "heartbeat_key", "password", "pass", "passwd", "private_key", "privatekey",
        "authorization", "cookie", "secret_key", "secretkey", "access_key", "accesskey",
    };
    return std::any_of(std::begin(names), std::end(names), [&](const char* name) { return key == name; });
}

inline constexpr const char* kRedacted = "********";

/// 把响应中的密钥换成占位符：适配器 Token、AI 与各服务的 Key、邮件口令、Webhook 地址等。
inline void redactSecrets(json& value, const std::string& parent = {}) {
    if (value.is_object()) {
        for (auto it = value.begin(); it != value.end(); ++it) {
            const bool webhookChannel=value.contains("kind") && value["kind"].is_string() && value["kind"]=="webhook";
            if (webhookChannel && (it.key() == "headers" || it.key() == "body_template")) { it.value() = kRedacted; continue; }
            const bool hidden = sensitiveField(it.key()) || ((parent == "webhook" || webhookChannel) && (it.key() == "url" || it.key() == "sign_secret"));
            if (hidden && it.value().is_string()) {
                if (!it.value().get_ref<const std::string&>().empty()) it.value() = kRedacted;
            } else {
                redactSecrets(it.value(), it.key());
            }
        }
    } else if (value.is_array()) {
        for (auto& item : value) redactSecrets(item, parent);
    }
}

inline constexpr size_t kMaxRestrictedResponse = 16 * 1024 * 1024;

/// 受限管理员的响应：JSON（或以 { [ 开头的文本）脱敏后返回；过大或无法解析的 JSON 不能安全脱敏，
/// 换成拒绝说明，绝不原样放行。返回 nullopt 表示不是 JSON，原样返回（文件下载、图片等）。
inline std::optional<std::string> restrictedResponseBody(const std::string& contentType, const std::string& body,
                                                         bool* refused = nullptr) {
    if (refused) *refused = false;
    const auto first = body.find_first_not_of(" \t\r\n");
    const bool jsonType = contentType.find("json") != std::string::npos;
    const bool jsonText = contentType.find("text") != std::string::npos && first != std::string::npos &&
                          (body[first] == '{' || body[first] == '[');
    if (!jsonType && !jsonText) return std::nullopt;
    auto refuse = [&](const char* message) {
        if (refused) *refused = true;
        return json{{"code", 403}, {"message", message}}.dump();
    };
    if (body.size() > kMaxRestrictedResponse) return refuse("response too large for restricted access");
    json value = json::parse(body, nullptr, false);
    if (value.is_discarded()) return jsonType ? std::optional<std::string>(refuse("response cannot be redacted")) : std::nullopt;
    redactSecrets(value);
    return value.dump();
}

// ─── HTTP ───────────────────────────────────────────────────────
struct HttpResult { int status = 0; json body; };

inline HttpResult httpJson(const std::string& method, const std::string& url,
                           const std::vector<std::pair<std::string, std::string>>& headers = {},
                           const std::string& body = {}, const std::string& contentType = {}) {
    const auto parts = splitHttpsUrl(url);
    // OIDC 端点不带查询串；带了就不请求，免得 drogon 二次编码出错。
    if (!parts || parts->pathQuery.find('?') != std::string::npos) return {};
    // 独立事件循环：同步请求不占用管理面板与适配器的循环。
    trantor::EventLoopThread loop("sso-http"); loop.run();
    auto client = drogon::HttpClient::newHttpClient(parts->origin, loop.getLoop(), false, true);
    auto req = drogon::HttpRequest::newHttpRequest();
    req->setPath(parts->pathQuery);
    req->setMethod(method == "POST" ? drogon::Post : method == "DELETE" ? drogon::Delete : drogon::Get);
    req->addHeader("Accept", "application/json");
    for (const auto& [name, value] : headers) req->addHeader(name, value);
    if (!body.empty()) {
        req->addHeader("Content-Type", contentType.empty() ? "application/json" : contentType);
        req->setBody(body);
    }
    const auto [result, response] = client->sendRequest(req, 10.0);
    if (result != drogon::ReqResult::Ok || !response || response->body().size() > 1024 * 1024) return {};
    return {static_cast<int>(response->statusCode()), json::parse(response->body(), nullptr, false)};
}

// ─── 配置 ───────────────────────────────────────────────────────
inline json config(ConfigManager& cfg) {
    json value = cfg.get<json>("webui/sso", json::object());
    if (!value.is_object()) value = json::object();
    if (!value.contains("bdc") || !value["bdc"].is_object()) value["bdc"] = json::object();
    if (!value.contains("providers") || !value["providers"].is_array()) value["providers"] = json::array();
    return value;
}

inline bool saveConfig(ConfigManager& cfg, const json& value) {
    cfg.set<json>("webui/sso", value);
    return cfg.save();
}

/// 各适配器配置的骰娘 Key（bdc_ 前缀）。任一把都能登记 BDC 登录。
inline std::vector<std::string> bdcApiKeys(ConfigManager& cfg) {
    std::vector<std::string> keys;
    const json all = cfg.getAll();
    if (!all.contains("adapters") || !all["adapters"].is_array()) return keys;
    for (const auto& adapter : all["adapters"]) {
        if (!adapter.is_object()) continue;
        const std::string key = adapter.value("heart_api_key", adapter.value("heartApiKey", std::string()));
        if (key.rfind("bdc_", 0) == 0 && std::find(keys.begin(), keys.end(), key) == keys.end()) keys.push_back(key);
    }
    return keys;
}

inline json* findProvider(json& conf, const std::string& id) {
    for (auto& provider : conf["providers"])
        if (provider.is_object() && provider.value("id", std::string()) == id) return &provider;
    return nullptr;
}

/// 提供方 id：字母数字、-、_，2~32 位。bdc 保留给内置提供方。
inline bool validProviderId(const std::string& id) {
    return id.size() >= 2 && id.size() <= 32 && id != "bdc" &&
        std::all_of(id.begin(), id.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
}

// ─── 发现文档 ────────────────────────────────────────────────────
struct Endpoints { std::string authorization, token, userinfo; };

inline std::optional<Endpoints> discover(const std::string& issuerRaw) {
    std::string issuer = issuerRaw;
    while (!issuer.empty() && issuer.back() == '/') issuer.pop_back();
    if (!splitHttpsUrl(issuer)) return std::nullopt;
    static std::mutex mutex;
    static std::map<std::string, std::pair<std::time_t, Endpoints>> cache;
    const auto now = std::time(nullptr);
    {
        std::lock_guard lock(mutex);
        const auto it = cache.find(issuer);
        if (it != cache.end() && now - it->second.first < 3600) return it->second.second;
    }
    const auto result = httpJson("GET", issuer + "/.well-known/openid-configuration");
    if (result.status != 200 || !result.body.is_object()) return std::nullopt;
    Endpoints endpoints{result.body.value("authorization_endpoint", std::string()),
                        result.body.value("token_endpoint", std::string()),
                        result.body.value("userinfo_endpoint", std::string())};
    if (!splitHttpsUrl(endpoints.authorization) || !splitHttpsUrl(endpoints.token) || !splitHttpsUrl(endpoints.userinfo))
        return std::nullopt;
    std::lock_guard lock(mutex);
    cache[issuer] = {now, endpoints};
    return endpoints;
}

// ─── App 登录 ────────────────────────────────────────────────────
// Dice!Next App 用系统浏览器授权：浏览器只把一次性代码送到本机回环地址（RFC 8252），
// App 再凭只有自己知道的 verifier 换取会话，浏览器本身不会得到会话。
struct AppReturn {
    int port = 0;
    std::string challenge;   // S256(verifier)，同时作为 App 核对回调的 state
};

inline bool isPkceToken(const std::string& value, size_t minSize, size_t maxSize) {
    return value.size() >= minSize && value.size() <= maxSize &&
        std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
}

inline std::optional<AppReturn> appReturnFrom(const std::string& port, const std::string& challenge) {
    if (port.empty() || port.size() > 5 || port.front() == '0' ||
        !std::all_of(port.begin(), port.end(), [](unsigned char c) { return std::isdigit(c); })) return std::nullopt;
    const int number = std::stoi(port);
    if (number < 1024 || number > 65535 || !isPkceToken(challenge, 43, 43)) return std::nullopt;
    return AppReturn{number, challenge};
}

inline std::string appReturnUrl(const AppReturn& app, const std::string& key, const std::string& value) {
    return "http://127.0.0.1:" + std::to_string(app.port) + "/sso?state=" + urlEncode(app.challenge) +
           "&" + urlEncode(key) + "=" + urlEncode(value);
}

inline bool verifierMatches(const std::string& verifier, const std::string& challenge) {
    return isPkceToken(verifier, 43, 128) && !challenge.empty() && pkceChallenge(verifier) == challenge;
}

// ─── 授权流程状态 ─────────────────────────────────────────────────
/// 只能取用一次、到期作废的内存记录；键为随机值。
template <typename Value, int Seconds>
class OneTimeStore {
public:
    static OneTimeStore& instance() { static OneTimeStore store; return store; }
    std::string put(Value value, std::time_t now = std::time(nullptr)) {
        std::lock_guard lock(mutex_);
        prune(now);
        if (items_.size() >= 200) return {};
        const std::string key = randomUrlToken(24);
        if (key.empty()) return {};
        items_[key] = {now, std::move(value)};
        return key;
    }
    std::optional<Value> take(const std::string& key, std::time_t now = std::time(nullptr)) {
        std::lock_guard lock(mutex_);
        prune(now);
        const auto it = items_.find(key);
        if (it == items_.end()) return std::nullopt;
        Value value = std::move(it->second.second);
        items_.erase(it);
        return value;
    }
private:
    void prune(std::time_t now) {
        for (auto it = items_.begin(); it != items_.end();)
            it = now - it->second.first > Seconds ? items_.erase(it) : std::next(it);
    }
    std::mutex mutex_;
    std::map<std::string, std::pair<std::time_t, Value>> items_;
};

struct Flow {
    std::string provider, verifier, redirectUri, base, purpose, bindToken;
    std::optional<AppReturn> app;
};
using FlowStore = OneTimeStore<Flow, kFlowSeconds>;

/// 授权成功、等待 App 领取的登录。
struct AppLogin { std::string provider, challenge; json identity; };
using AppLoginStore = OneTimeStore<AppLogin, kAppCodeSeconds>;

/// App 里发起的绑定：浏览器没有后台会话，由一次性票据代表已核对过的骰主。
struct BindTicket { std::string provider, base, bindToken; AppReturn app; };
using BindTicketStore = OneTimeStore<BindTicket, kAppCodeSeconds>;

/// 受限管理员在「指令测试」里只能以自己的 QQ 发言：发送者固定为登录身份，不能冒充骰主，
/// 也不能把自己设成骰娘自身（发送者等于 selfId 时按骰娘自身的最高权限处理）。
template <typename Message>
void bindTestSender(Message& msg, const std::string& qq, bool privateChat) {
    msg.senderId = qq;
    msg.selfId.clear();
    if (privateChat) msg.targetId = qq;
}

/// 一次性后台任务：析构时通知停止并等待结束。声明在它引用的对象之后，就能保证
/// 任务先于这些对象结束，进程退出时不会访问已经销毁的配置。
class BackgroundTask {
public:
    BackgroundTask() = default;
    BackgroundTask(const BackgroundTask&) = delete;
    BackgroundTask& operator=(const BackgroundTask&) = delete;
    ~BackgroundTask() { stop(); }

    template <typename Fn>
    void start(Fn&& fn) {
        stop();
        {
            std::lock_guard lock(mutex_);
            stopRequested_ = false;
        }
        thread_ = std::thread([this, fn = std::forward<Fn>(fn)]() mutable { fn(*this); });
    }
    /// 等待一段时间；期间收到停止请求则提前返回 false。
    bool waitFor(std::chrono::milliseconds duration) {
        std::unique_lock lock(mutex_);
        return !changed_.wait_for(lock, duration, [this] { return stopRequested_; });
    }
    bool stopRequested() {
        std::lock_guard lock(mutex_);
        return stopRequested_;
    }
    void stop() {
        {
            std::lock_guard lock(mutex_);
            stopRequested_ = true;
        }
        changed_.notify_all();
        if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
    }

private:
    std::mutex mutex_;
    std::condition_variable changed_;
    bool stopRequested_ = false;
    std::thread thread_;
};

// ─── 会话权限 ────────────────────────────────────────────────────
/// 会话身份对应的当前权限。口令会话与 API Key 为完整权限；第三方会话每次按当前配置与
/// 本地信任等级重新判定（身份被解绑、降级或第三方登录被关闭后立即失效）。
template <typename Router>
Role roleOf(const json& identity, ConfigManager& cfg, const Router& router, int* trustOut = nullptr) {
    if (trustOut) *trustOut = kTrustMaster;
    if (!identity.is_object() || identity.empty()) return Role::Full;
    const std::string kind = identity.value("kind", std::string());
    json conf = config(cfg);
    if (kind == "bdc") {
        if (!conf["bdc"].value("enabled", false)) return Role::None;
        const int trust = router.panelTrustOfQQ(identity.value("qq", std::string()));
        if (trustOut) *trustOut = trust;
        return roleForTrust(trust);
    }
    if (kind == "oidc") {
        const json* provider = findProvider(conf, identity.value("provider", std::string()));
        if (!provider || !provider->value("enabled", true)) return Role::None;
        const std::string sub = identity.value("sub", std::string());
        for (const auto& binding : provider->value("bindings", json::array()))
            if (binding.is_object() && binding.value("sub", std::string()) == sub) return Role::Full;
        return Role::None;
    }
    return Role::None;
}

} // namespace dice::sso
