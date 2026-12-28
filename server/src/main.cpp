#include "common/logger.h"
#include "common/bounded_executor.h"
#include "common/deferred_reply_queue.h"
#include "common/types.h"
#include "common/utils.h"
#include "common/reply_content.h"
#include "common/hot_reload.h"
#include "common/version.h"
#include "config/config_manager.h"
#include "config/scoped_settings.h"
#include "config/group_event_rules.h"
#include "storage/database.h"
#include "storage/migration.h"
#include "storage/legacy_importer.h"

#include <drogon/HttpAppFramework.h>
#include <drogon/HttpRequest.h>
#include <drogon/HttpResponse.h>

#include "service/api_service.h"
#include "service/feedback_host.h"
#include "service/heart_settings.h"
#include "service/http_diagnostics.h"
#include "service/mcp_service.h"
#include "service/http_auth_path.h"
#include "service/web_auth.h"          // WebUI 登录鉴权
#include "service/external_webui_access.h" // 外部 WebUI 访问控制开关
#include "service/webui_legacy.h"
#include "service/sso_routes.h"        // WebUI 第三方登录（OpenID Connect）
#include "service/chat_image.h"        // 模拟聊天图片本地化
#include "service/chat_history.h"
#include "service/image_host.h"        // 图床（QQ 官方富媒体需要公网 URL）
#include "service/image_resource_api.h"
#include "service/image_resource_documents.h"
#include "service/ai_polish.h"         // AI 回复润色
#include "service/ai_translate.h"      // AI 回复翻译（.lang 自定义语言）
#include "service/ai_chat_history.h"
#include "service/ai_chat.h"           // 智能化阶段A：AI 对话回复
#include "service/ai_memory.h"         // 智能化阶段B/C：群聊滚动摘要 + 长期事实记忆
#include "service/chat_persistence.h"  // 聊天记录是否写入 chat.db
#include "service/ai_tools.h"          // 智能化阶段D：AI 工具调用（掷骰/抽牌/查卡）
#include "service/ai_npc.h"            // 智能化阶段E：NPC 扮演
#include "service/ai_vision.h"         // 多模态图像识别
#include "service/ai_speech.h"         // 语音识别
#include "service/ai_usage.h"          // AI 用途分配与选模型
#include "service/knowledge_search.h"   // AI 知识库
#include "service/ai_worker.h"         // AI 后台线程（AI 调用不再阻塞消息管线）
#include "service/heart_service.h"     // 心跳上报（heart.dice.zone）
#include "service/cloudban_service.h"  // 云黑名单同步（cloudban.dice.zone）
#include "service/backup_service.h"
#include "service/lua_event_bridge.h"
#include "platform/instance_guard.h"   // 必须在 tray_win.h(<windows.h>) 之前：先引 winsock2.h
#include "platform/startup_guard.h"
#ifndef _WIN32
#include "platform/posix_update.h"
#endif
#include "platform/autostart_win.h"    // Windows 注册表开机自启；其他平台提供 no-op 接口。
#include "platform/tray_win.h"
#include "platform/app_host_win.h"   // 由 Dice!Next App 拉起时：App 管托盘与退出
#include "platform/crash_diag_win.h"
#include "adapter/adapter_interface.h"
#include "adapter/adapter_manager.h"
#include "adapter/onebot_member_snapshot.h"
#include "adapter/onebot_v11_adapter.h"
#include "adapter/milky_adapter.h"
#include "adapter/qq_official_adapter.h"
#include "core/command_router.h"
#include "service/legacy_punish.h"
#include "core/plugin_command_priority.h"
#include "core/playground_reply.h"
#include "core/friend_approval_policy.h"
#include "core/causal/causal_rule_manager.h"
#include "core/causal/cooldown_manager.h"
#include "core/causal/counter_store.h"
#include "core/mod/js_plugin_manager.h"
#include "core/identity/seal_id.h"
#include "core/mod/lua_plugin_manager.h"
#include "core/mod/legacy_log_context.h"
#include "core/deck/deck_file_utils.h"
#include "i18n/i18n.h"
#include "i18n/locale_resolver.h"

#include <optional>
#include <cmath>
#include <algorithm>
#include <cctype>
#include <cstdlib>

#include <iostream>
#include <string>
#include <fstream>
#include <csignal>
#include <atomic>
#include <clocale>
#include <thread>
#include <memory>
#include <mutex>
#include <chrono>
#include <vector>
#include <filesystem>
#include <unordered_map>
#include <unordered_set>
#if defined(__linux__)
#include <malloc.h>
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace {

bool isDiceFlatsManagedMode() {
    const char* raw = std::getenv("MODE");
    if (!raw) return false;
    std::string mode(raw);
    std::transform(mode.begin(), mode.end(), mode.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return mode == "diceflats";
}

bool isLoopbackPeer(const drogon::HttpRequestPtr& req) {
    return dice::webui::isLoopbackIp(req->peerAddr().toIp());
}

/// Embedded WebView on the phone talks to loopback. Skip panel password there;
/// Windows / Linux / macOS packages and any non-loopback client still require it.
bool localAppSession(const drogon::HttpRequestPtr& req) {
#ifdef __ANDROID__
    return isLoopbackPeer(req);
#else
    (void)req;
    return false;
#endif
}

/// First-time panel password may only be created from the phone itself. A LAN
/// peer that hits setup first would otherwise take over an empty instance.
bool allowFirstPasswordSetup(const drogon::HttpRequestPtr& req) {
#ifdef __ANDROID__
    return isLoopbackPeer(req);
#else
    (void)req;
    return true;
#endif
}

/// 按 UTF-8 构造文件系统路径：Windows 的 narrow ifstream/ofstream 把路径当系统码页
/// (中文系统=GBK)，用它打开 UTF-8 的中文文件名会失败；用 u8string 构造的 path 才正确
/// (Windows 内部转 wide)。用于一切「按用户给的名字开文件」的场景（文件名编码）。
inline std::filesystem::path u8path(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}

// 路径 → UTF-8 窄串：Windows 上 path::string() 走 ANSI 代码页，文件名含 GBK 无映射
// 字符（emoji 等）会抛 system_error（Server 2012/2016 启动崩溃根因）。u8string 永不抛。
static inline std::string dnx_u8str(const std::filesystem::path& p) {
    auto u = p.u8string();
    return std::string(u.begin(), u.end());
}

constexpr const char* kLegacyWebSessionCookie = "dice_session";

drogon::Cookie makeWebSessionCookie(const std::string& name,
                                    const std::string& token,
                                    int persistentSeconds = 0) {
    drogon::Cookie cookie(name, token);
    cookie.setPath("/");
    cookie.setHttpOnly(true);
    cookie.setSameSite(drogon::Cookie::SameSite::kLax);
    if (persistentSeconds > 0) cookie.setMaxAge(persistentSeconds);
    return cookie;
}

// 第三方登录接口用的 Cookie：maxAge >0 持久、0 浏览器会话、<0 立即过期。
drogon::Cookie makeSsoCookie(const std::string& name, const std::string& value, int maxAge) {
    drogon::Cookie cookie = makeWebSessionCookie(name, value, maxAge > 0 ? maxAge : 0);
    if (maxAge < 0) cookie.setMaxAge(0);
    return cookie;
}

drogon::Cookie makeExpiredWebSessionCookie(const std::string& name) {
    drogon::Cookie cookie = makeWebSessionCookie(name, "");
    cookie.setMaxAge(0);
    return cookie;
}

// Stores a panel password that satisfies the policy, together with the mark
// that lets the login page know so. The caller saves the config.
void storePanelPassword(dice::ConfigManager& config, const std::string& password) {
    const auto stored = dice::WebAuth::hashPassword(password);
    config.set<std::string>("webui/password", stored);
    config.set<std::string>("webui/password_checked", dice::WebAuth::checkedMark(stored));
}

// Prefer the installation-specific cookie. During the upgrade window, accept
// the old shared name as a fallback so an existing session can be migrated by
// /api/auth/status without forcing an otherwise unnecessary login.
bool findValidWebSession(dice::WebAuth& auth,
                         const drogon::HttpRequestPtr& req,
                         const std::string& sessionCookieName,
                         std::string* token = nullptr,
                         bool* usedLegacyCookie = nullptr) {
    if (token) token->clear();
    if (usedLegacyCookie) *usedLegacyCookie = false;

    const std::string current = req->getCookie(sessionCookieName);
    if (!current.empty() && auth.validToken(current)) {
        if (token) *token = current;
        return true;
    }
    if (sessionCookieName == kLegacyWebSessionCookie) return false;

    const std::string legacy = req->getCookie(kLegacyWebSessionCookie);
    if (!legacy.empty() && auth.validToken(legacy)) {
        if (token) *token = legacy;
        if (usedLegacyCookie) *usedLegacyCookie = true;
        return true;
    }
    return false;
}

// Revoke every session token from this request that belongs to the current
// instance. A same-host legacy cookie owned by another instance is untouched
// because it cannot validate against this instance's token store.
void revokeRequestWebSessions(dice::WebAuth& auth,
                              const drogon::HttpRequestPtr& req,
                              const std::string& sessionCookieName) {
    const std::string current = req->getCookie(sessionCookieName);
    if (!current.empty() && auth.validToken(current)) auth.revoke(current);

    if (sessionCookieName == kLegacyWebSessionCookie) return;
    const std::string legacy = req->getCookie(kLegacyWebSessionCookie);
    if (!legacy.empty() && legacy != current && auth.validToken(legacy)) auth.revoke(legacy);
}

/// Request a graceful restart. Windows starts a successor manager which waits
/// for this process to exit; POSIX returns a restart code to the foreground
/// manager. Both wait for ports, databases and locks to close before applying
/// an authorized pending update. A direct POSIX core execs itself after shutdown.
/// None of these paths goes through a shell.
#ifndef _WIN32
std::atomic<bool> g_restartRequested{false};
#endif
inline void relaunchSelf() {
#if defined(_WIN32) || defined(_WIN64)
    wchar_t exePath[MAX_PATH] = {0};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH) > 0) {
        namespace fs = std::filesystem;
        const fs::path self(exePath);
        std::error_code ec;
        // Packaged layout: <root>\dice-next.exe starts <root>\app\dice-next-core.exe.
        fs::path target = self.parent_path().parent_path() / L"dice-next.exe";
        if (!fs::is_regular_file(target, ec)) target = self;

        std::wstring cmd = L'"' + target.wstring() + L'"' + L" --after " +
                           std::to_wstring(GetCurrentProcessId());
        std::vector<wchar_t> buf(cmd.begin(), cmd.end()); buf.push_back(0);
        const std::wstring workingDir = target.parent_path().wstring();
        STARTUPINFOW si{}; si.cb = sizeof(si);
        PROCESS_INFORMATION pi{};
        // Under the desktop App (DICENEXT_APP_STOP_EVENT set), relaunch silently
        // with CREATE_NO_WINDOW so updating or restarting the core never pops up
        // a stray console window. Standalone launches still get a fresh console.
        const DWORD creationFlags =
            static_cast<DWORD>(dice::app_host::relaunchCreationFlags(dice::app_host::managed()));
        if (CreateProcessW(target.c_str(), buf.data(), nullptr, nullptr, FALSE,
                           creationFlags, nullptr,
                           workingDir.empty() ? nullptr : workingDir.c_str(), &si, &pi)) {
            CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
        }
    }
#else
    g_restartRequested.store(true);
#endif
    std::thread([] {
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        drogon::app().quit();   // 解阻塞 app.run() → 进程退出 → 启动器随后拉起新实例
    }).detach();
}

/// Set console to UTF-8 mode (cross-platform)
void setupConsole() {
#if defined(_WIN32) || defined(_WIN64)
    if (dice::app_host::managed()) {
        // Detach any console accidentally inherited from an older core/launcher
        // that used CREATE_NEW_CONSOLE during an update.
        dice::app_host::detachManagedConsole();
    } else {
        SetConsoleOutputCP(CP_UTF8);
        SetConsoleCP(CP_UTF8);
        // Enable ANSI escape sequences on Windows 10+
        HANDLE hOut = GetStdHandle(STD_OUTPUT_HANDLE);
        if (hOut != INVALID_HANDLE_VALUE) {
            DWORD mode = 0;
            if (GetConsoleMode(hOut, &mode)) {
                mode |= ENABLE_VIRTUAL_TERMINAL_PROCESSING;
                SetConsoleMode(hOut, mode);
            }
        }
    }
#endif
    // Set C locale to user's preferred locale (UTF-8 on modern systems)
    std::setlocale(LC_ALL, ".utf8");
    // Also try common fallback names
    if (std::setlocale(LC_ALL, nullptr) == nullptr) {
        std::setlocale(LC_ALL, "en_US.UTF-8");
    }
}

std::atomic<bool> g_running{true};

void signalHandler(int signal) {
    DICE_LOG_INFO("Received signal {}, shutting down...", signal);
    g_running.store(false);
}

// `.growall` → `grow all`：海豹允许省略插件指令与参数之间的空格。内置指令认得的
// 前缀至少一样长时归内置指令。返回补上空格的正文；首词本身就是指令名或都对不上时为空。
static std::string separatedPluginCommand(dice::JsPluginManager& jsMod,
                                          const dice::CommandRouter& cmdRouter,
                                          const dice::Message& msg, const std::string& body) {
    const std::string word = body.substr(0, body.find_first_of(" \t"));
    if (word.empty() || !jsMod.ready() || dice::plugin_command_priority::isReservedCoreCommand(word)
        || cmdRouter.isLegacyTextCommandName(word) || jsMod.hasCommand(msg, word)) return {};
    const std::string name = jsMod.commandPrefix(msg, word);
    if (name.empty() || name.size() <= dice::plugin_command_priority::coreCommandPrefix(word).size()) return {};
    return name + " " + dice::utils::trim(body.substr(name.size()));
}

// A message that @s another account is normally treated as "for another bot" and
// ignored — but plugin commands may use that @ as a target/argument. Probe both
// plugin runtimes without executing a rule, using the same gates as dispatch.
static bool pluginCommandMatches(dice::JsPluginManager& jsMod,
                                 dice::LuaPluginManager& luaMod,
                                 dice::CommandRouter& cmdRouter,
                                 const dice::Message& msg) {
    auto body = cmdRouter.commandBody(msg.content);
    if (!body || body->empty()) return false;
    std::string w = *body;
    if (auto sp = w.find_first_of(" \t"); sp != std::string::npos) w = w.substr(0, sp);
    if (jsMod.ready() && jsMod.hasCommand(msg, w)) return true;
    if (!separatedPluginCommand(jsMod, cmdRouter, msg, *body).empty()) return true;
    if (!luaMod.ready()) return false;
    const bool isPrivate = msg.type == dice::MessageType::kPrivate;
    const std::string gid = isPrivate ? std::string() : msg.targetId;
    const std::string nick = msg.senderName.empty() ? msg.senderId : msg.senderName;
    const std::string card = msg.extra.is_object()
        ? msg.extra.value("card", std::string()) : std::string();
    const int trust = cmdRouter.legacyTrustLevel(msg);
    return luaMod.hasCommandTrigger(w, msg.senderId, gid, nick, card,
                                    isPrivate, trust, msg.platform, msg.adapterId)
        || luaMod.hasCommandTrigger("." + w, msg.senderId, gid, nick, card,
                                    isPrivate, trust, msg.platform, msg.adapterId);
}

void printBanner() {
    const char* banner = R"(
      ____      __    _____    _____    __    _   __    _____  _  __    ______
     / __ \    / /\  / ___/\  / ___/\  / /\  / | / /\  / ___/\ \ \/ /\ /_  __/\
    / / / /\  / / / / /\__\/ / __/ \/ /_/ / /  |/ / / / __/ \/  >  / / \/ /_\/
   / /_/ / / / / / / /___   / /__\/  __ \/ / /|  / / / /__\/   /  <\/  / / /
  /_____/ / /_/ / /_____/\ /____/\  /_/\  /_/ |_/ / /____/\   /_/\_\  /_/ /
  \_____\/  \_\/  \_____\/ \____\/  \_\/  \_\/ \_\/ \____\/   \_\/_/  \_\/

)";
    std::cout << banner
              << "   Dice!Next " << dice::releaseTag() << '\n'
              << "   Roll the dice. Shape the story.\n" << std::endl;
}

void printStartupInfo(const dice::ConfigManager& configMgr,
                      const dice::Database& /*db*/,
                      const dice::HotReloadMonitor* hotReload) {
    auto config = configMgr.getAll();

    std::string host   = configMgr.get<std::string>("server/host", "0.0.0.0");
    int         port   = configMgr.get<int>("server/port", 18088);
    std::string apiKey = configMgr.get<std::string>("server/api_key", "");
    std::string dbPath = configMgr.get<std::string>("server/db_path", "./data/dice.db");

    std::cout << "\n";
    std::cout << "  ┌─────────────────────────────────────────────┐\n";
    std::cout << "  │  Dice!Next — System Ready              │\n";
    std::cout << "  ├─────────────────────────────────────────────┤\n";
    std::cout << "  │  HTTP Server : " << host << ":" << port;
    for (int i = 0; i < 22 - static_cast<int>(std::to_string(port).size()); ++i)
        std::cout << " ";
    std::cout << "│\n";

    const std::string apiKeyMask = apiKey.empty() ? std::string("not set") : apiKey.substr(0, 4) + "****";
    std::cout << "  │  API Key     : " << apiKeyMask;
    for (int i = 0; i < 22 - static_cast<int>(apiKeyMask.size()); ++i)
        std::cout << " ";
    std::cout << "│\n";

    std::cout << "  │  Database    : " << dbPath;
    for (int i = 0; i < 22 - static_cast<int>(dbPath.size()); ++i)
        std::cout << " ";
    std::cout << "│\n";

    std::cout << "  │  Hot Reload  : ";
    if (hotReload && hotReload->isRunning()) {
        std::cout << "ENABLED (watching config/, data/)";
        for (int i = 0; i < 4; ++i) std::cout << " ";
    } else {
        std::cout << "DISABLED";
        for (int i = 0; i < 16; ++i) std::cout << " ";
    }
    std::cout << "│\n";

    std::cout << "  └─────────────────────────────────────────────┘\n";
    std::cout << "\n  Press Ctrl+C to stop.\n\n";
}

}  // anonymous namespace

static int realMain(int argc, char* argv[]) {
    // ── 崩溃诊断兜底：Server 2012/2016 上「已停止工作」(BEX64 @ ucrtbase) 无法本地
    // 复现 → 任何一种死法（SEH/未捕获C++异常/CRT invalid parameter/abort）都会把
    // 死因写到 data/logs/crash_*.txt（异常码+模块偏移+启动阶段+what()）。
    static std::string s_buildTag = dice::versionString() + "(" + std::to_string(dice::buildNumber()) + ")";
    dice::crashdiag::install(s_buildTag.c_str());
    // 诊断自测（隐藏参数）：--crash-test=throw|abort|av 触发对应死法，验证 crash_*.txt 生成。
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--crash-test=throw") { dice::crashdiag::setPhase("crash-test"); throw std::runtime_error("crash-test: uncaught"); }
        if (a == "--crash-test=abort") { dice::crashdiag::setPhase("crash-test"); std::abort(); }
        if (a == "--crash-test=av")    { dice::crashdiag::setPhase("crash-test"); volatile int* p = nullptr; *p = 1; }
    }
    dice::crashdiag::setPhase("main:chdir");
    // Windows working-directory preparation and temp checks already ran in main,
    // before installing crash diagnostics or opening any persistent files.

    // ── 0. Setup console for UTF-8 output ───────────────────
    setupConsole();

    // ── 1. Initialize logger ─────────────────────────────────
    dice::crashdiag::setPhase("logger");
    dice::initLogger("info");
    DICE_LOG_INFO_M("系统", "正在启动 Dice!Next。");
    // A restore uploaded from the WebUI is only applied during startup, before
    // config/database/plugin files are opened.  This is the safe point to
    // replace an entire data directory.
    {
        std::string restoreNotice;
        if (!dice::backup::applyPendingRestore(restoreNotice)) {
            DICE_LOG_ERROR("{}", restoreNotice);
            return 1;
        }
        if (!restoreNotice.empty()) DICE_LOG_WARN("{}", restoreNotice);
    }

    // ── 2. Register signal handlers ──────────────────────────
    std::signal(SIGINT, signalHandler);
    std::signal(SIGTERM, signalHandler);

    // ── 3. Load configuration ────────────────────────────────
    dice::crashdiag::setPhase("config");
    std::string configPath = "config";
    int argIndex = 1;
#if defined(_WIN32) || defined(_WIN64)
    // Handed over by the previous instance when no launcher sits beside this
    // executable (a build tree): wait for it to disappear before claiming the
    // port or the single-instance lock.  In a package dice-next.exe consumes
    // this argument itself and never forwards it.
    if (argc > argIndex + 1 && std::string(argv[argIndex]) == "--after") {
        const DWORD previousId = static_cast<DWORD>(std::strtoul(argv[argIndex + 1], nullptr, 10));
        if (HANDLE previous = OpenProcess(SYNCHRONIZE, FALSE, previousId)) {
            WaitForSingleObject(previous, 30000);
            CloseHandle(previous);
        }
        argIndex += 2;
    }
#endif
    if (argc > argIndex) {
        configPath = argv[argIndex];
    }

    dice::ConfigManager configMgr(configPath);
    const bool configLoaded = configMgr.load();
    dice::configureLogger(configMgr.getAll());
    configMgr.onConfigChanged([&configMgr] { dice::configureLogger(configMgr.getAll()); });
    if (configLoaded) dice::ai::ensureMigrated(configMgr);   // 旧版 AI 模型设置 → 提供商/模型/用途分配
    const bool obsoleteDefaultConfigDiscarded = configMgr.discardedObsoleteDefaultConfig();
    if (configLoaded) {
        // Consume settings written by builds that exposed legacy Dice! fields
        // without wiring them to runtime behaviour. Values with a current
        // equivalent are migrated; obsolete concepts are removed permanently.
        const auto all = configMgr.getAll();
        const auto diceCfg = all.value("dice", nlohmann::json::object());
        bool changed = false;
        auto moveInt = [&](const char* oldKey, const char* newKey, int lo, int hi) {
            if (!diceCfg.contains(oldKey) || !diceCfg[oldKey].is_number_integer()) return;
            configMgr.set<int>(std::string("dice/") + newKey,
                std::clamp(diceCfg[oldKey].get<int>(), lo, hi));
            changed = configMgr.erase(std::string("dice/") + oldKey) || changed;
        };
        moveInt("inactive_user_line", "user_record_days", 0, 3650);
        moveInt("group_invalid_size", "max_group_size", 0, 100000);
        if (diceCfg.contains("allow_stranger") && diceCfg["allow_stranger"].is_number_integer()) {
            const int policy = diceCfg["allow_stranger"].get<int>();
            configMgr.set<std::string>("events/friend_policy",
                policy <= 0 ? "whitelist" : policy == 1 ? "group_used" : "nonblacklist");
            changed = configMgr.erase("dice/allow_stranger") || changed;
        }
        const auto chatCfg = all.value("chat", nlohmann::json::object());
        if (chatCfg.contains("retention_days") && chatCfg["retention_days"].is_number_integer()) {
            configMgr.set<int>("dice/chat_retention_days",
                std::clamp(chatCfg["retention_days"].get<int>(), 0, 3650));
            changed = configMgr.erase("chat/retention_days") || changed;
        }
        for (const char* key : {"private_mode", "check_group_license", "leave_discuss",
                                "cloud_visible", "cloud_black_share"}) {
            changed = configMgr.erase(std::string("dice/") + key) || changed;
        }
        if (changed) {
            if (!configMgr.save()) {
                DICE_LOG_WARN("Failed to persist normalized system settings");
            } else {
                DICE_LOG_INFO("Legacy system settings were mapped to current runtime settings");
            }
        }
    }
    // 统一时区：server/timezone_minutes（相对 UTC 的分钟偏移，东为正；
    // 缺省/INT_MIN = 跟随系统本地时区）。所有面向用户的展示/上传时间都走它。
    dice::utils::setTimezoneOffset(configMgr.get<int>(
        "server/timezone_minutes", (std::numeric_limits<int>::min)()));
    {
        const int offset = dice::utils::effectiveTimezoneOffsetMinutes();
        DICE_LOG_INFO_M("日志", "日志会话使用服务器时区 UTC{}{:02d}:{:02d}；最低记录级别为 {}。",
            offset < 0 ? "-" : "+", std::abs(offset) / 60, std::abs(offset) % 60,
            dice::logLevelName(dice::logRecordingLevel()));
    }
    bool adaptersNeedExport = !configLoaded || configMgr.createdOnLoad();
    const std::string databasePathForRecovery = configLoaded
        ? configMgr.get<std::string>("server/db_path", "./data/dice.db")
        : configMgr.recoveryDatabasePath("./data/dice.db");
    if (!configLoaded)
        DICE_LOG_ERROR_M("配置", "配置文件无效；数据库打开后将尝试从有效快照恢复配置。");
    else
        DICE_LOG_SUCCESS_M("配置", "已读取配置目录「{}」。", configPath);

    // ── 3.4. 单实例守卫（同一套数据只允许一个进程）────────────
    {
        namespace fs = std::filesystem;
        const std::string& dbp = databasePathForRecovery;
        fs::path dataDir = fs::path(dbp).parent_path();
        if (dataDir.empty()) dataDir = ".";
        std::error_code ec; fs::create_directories(dataDir, ec);
        std::string lockPath = (dataDir / ".instance.lock").string();
        if (!dice::acquireInstanceLock(lockPath)) {
            DICE_LOG_ERROR("同一数据目录 '{}' 已有一个 Dice!Next 实例在运行，本次启动取消。", dataDir.string());
            std::cerr << "\n[Dice!Next] 检测到同一套数据已有实例在运行（数据目录: " << dataDir.string()
                      << "）。\n  同一套数据不能同时运行多个进程。\n  若确认没有其他实例，请删除 "
                      << lockPath << " 后重试。\n" << std::endl;
            return 1;
        }
    }

    // ── 4. Open database ─────────────────────────────────────
    dice::crashdiag::setPhase("database");
    const std::string dbPath = databasePathForRecovery;
    // Prepare advisory addresses in the background during startup, not on dialog open.
    dice::NetworkInfoService networkInfo;
    networkInfo.start();
    dice::Database db;
    if (!db.open(dbPath)) {
        DICE_LOG_ERROR_M("数据库", "主数据库「{}」打开失败，本次启动中止。", dbPath);
        return 1;
    }
    if (auto* configStorage = db.getStorage()) {
        auto persistConfigSnapshot = [configStorage](const dice::json& snapshot) {
            const std::string key = "system_config_snapshot";
            auto rows = configStorage->get_all<dice::DiceConfigRow>(
                sqlite_orm::where(sqlite_orm::c(&dice::DiceConfigRow::key) == key));
            if (rows.empty()) configStorage->insert(dice::DiceConfigRow{0, key, snapshot.dump()});
            else { rows.front().value = snapshot.dump(); configStorage->update(rows.front()); }
        };
        configMgr.setSnapshotWriter(persistConfigSnapshot);
        if (!configLoaded) {
            try {
                const auto rows = configStorage->get_all<dice::DiceConfigRow>(
                    sqlite_orm::where(sqlite_orm::c(&dice::DiceConfigRow::key) == "system_config_snapshot"));
                if (!rows.empty() && configMgr.restoreSnapshot(dice::json::parse(rows.front().value)) && configMgr.save()) {
                    adaptersNeedExport = false;
                    DICE_LOG_WARN("Invalid configuration files restored from the last database snapshot");
                } else if (obsoleteDefaultConfigDiscarded) {
                    // Never let the historical default_config.json migration
                    // overwrite a populated database with factory defaults.
                    // The file was discarded because it is not authoritative;
                    // without a durable snapshot there is no safe recovery.
                    DICE_LOG_ERROR("Obsolete default_config.json was discarded, but no valid database configuration snapshot exists; refusing to overwrite current database settings");
                    return 1;
                } else {
                    // A pre-snapshot installation still has adapter rows in the
                    // database. Start from safe defaults once, then export those
                    // rows into adapters.json below.
                    if (!configMgr.save()) return 1;
                    DICE_LOG_WARN("No database configuration snapshot found; created safe split defaults");
                }
            } catch (const std::exception& e) {
                DICE_LOG_ERROR("Database configuration snapshot recovery failed: {}", e.what());
                return 1;
            }
        } else {
            configMgr.save();
        }
        try { dice::mcp::resetRestoredAccess(configMgr, persistConfigSnapshot); }
        catch (const std::exception& e) { DICE_LOG_ERROR_M("MCP", "备份恢复后的访问保护未完成：{}；本次启动中止。", e.what()); return 1; }
    }

    // ── 4.45. 解析可用的 WebUI 端口（被占用则自动 +1 并写回配置）──
    // 放在配置恢复之后：安卓首次启动时 config 目录已存在但为空，配置由上面补建。
    {
        int wantPort = configMgr.get<int>("server/port", 18088);
        uint16_t got = dice::findAvailablePort(static_cast<uint16_t>(wantPort));
        if (got != wantPort) {
            DICE_LOG_WARN("WebUI 端口 {} 已被占用，自动改用 {} 并写入配置文件。", wantPort, got);
            configMgr.set<int>("server/port", static_cast<int>(got));
            configMgr.save();
        }
    }

    // ── 4.5. Initialize i18n from the validated/recovered config ──
    if (dice::mcp::restoreResetPending()) {
        DICE_LOG_ERROR_M("MCP", "备份恢复后的访问保护未完成，缺少可写的配置快照存储；本次启动中止。");
        return 1;
    }
    dice::IAdapter::setPresentationStyle(dice::presentationStyleFromString(
        configMgr.get<std::string>("dice/message_format", "traditional")));
    std::string i18nDir = configMgr.get<std::string>("i18n/resource_dir", "i18n");
    std::string defaultLocaleCode = configMgr.get<std::string>("i18n/default_locale", "zh-Hans");
    dice::I18n i18n(i18nDir, dice::localeFromString(defaultLocaleCode));
    if (!i18n.load()) {
        DICE_LOG_WARN_M("回复翻译", "没有加载到翻译资源，回复可能显示未解析的词条名称。");
    } else {
        DICE_LOG_SUCCESS_M("回复翻译", "回复翻译已就绪：默认语言「{}」，共 {} 种语言。",
            defaultLocaleCode, i18n.availableLocales().size());
    }
    // Persona system initialized later (after DB open + migration)

    // ── 5. Run migration ────────────────────────────────────
    dice::crashdiag::setPhase("migration");
    dice::Migration migration(db);
    if (!migration.migrate()) {
        DICE_LOG_ERROR_M("数据库", "数据库结构升级失败，本次启动中止。");
        return 1;
    }

    // Load editable-template overrides from DB into the i18n engine.
    if (auto* st0 = db.getStorage()) {
        try {
            const auto legacyTextUpgrade = dice::legacyv2::upgradeLegacyCheckTexts(db);
            if (!legacyTextUpgrade.value("alreadyApplied", false) && (legacyTextUpgrade.value("restored", 0) || legacyTextUpgrade.value("conflicts", 0)))
                DICE_LOG_INFO("Legacy check text upgrade: restored={}, conflicts={}",
                    legacyTextUpgrade.value("restored", 0), legacyTextUpgrade.value("conflicts", 0));
        } catch (const std::exception& error) { DICE_LOG_WARN("Legacy check text upgrade deferred: {}", error.what()); }
        try {
            int n = 0;
            for (auto& r : st0->get_all<dice::I18nOverrideRow>()) {
                i18n.setOverride(dice::localeFromString(r.locale), r.key, r.value, dice::contentFormatFromString(r.format)); ++n;
            }
            if (n) DICE_LOG_INFO("i18n: loaded {} template override(s)", n);
        } catch (...) {}
    }

    // Install the image store before importing any legacy data or loading plugins.
    auto imageResources = std::make_shared<dice::image_resources::Service>("data");
    dice::image_resources::setDefault(imageResources);

    // ── 6. Check for legacy data ─────────────────────────────
    // Legacy data path: check config for explicit path, fall back to ./data/
    std::string legacyPath = configMgr.get<std::string>("migration/legacy_path",
        "./data/legacy");
    if (migration.needsLegacyImport(legacyPath)) {
        DICE_LOG_INFO_M("数据导入", "在「{}」检测到旧版数据，开始导入。", legacyPath);
        dice::LegacyImporter legacyImporter(db, legacyPath);
        auto report = legacyImporter.import(legacyPath);
        DICE_LOG_INFO_M("数据导入", "旧版数据导入结果：已导入 {} 项、失败 {} 项、警告 {} 项、跳过 {} 项。",
            report.totalImported, report.errors,
            report.warnings.size(), report.skippedItems.size());

        // Log warnings if any
        for (const auto& warn : report.warnings) {
            DICE_LOG_WARN_M("数据导入", "旧版数据导入提醒：{}", warn);
        }
    } else {
        DICE_LOG_DEBUG_M("数据导入", "目录「{}」没有检测到旧版数据，本次跳过导入。", legacyPath);
    }

    // 账号可能未连接，靠数据库中的适配器类型恢复旧版开关的继承关系。
    auto upgradeGroupRules = [&configMgr, &db] {
        const auto before = configMgr.getAll();
        auto after = before;
        auto platformFor = [&db](const std::string& id) -> std::string {
            int key;
            try { key = std::stoi(id); } catch (...) { return {}; }
            const auto row = db.getStorage()->get_pointer<dice::AdapterRow>(key);
            if (!row) return {};
            const auto type = static_cast<dice::AdapterType>(row->type);
            return type == dice::AdapterType::kOpenOPQ ? "onebot_v11" : dice::adapterTypeToString(type);
        };
        if (dice::group_event_rules::upgrade(after, platformFor) && configMgr.restoreSnapshot(after, &before))
            configMgr.save();
    };
    upgradeGroupRules();
    configMgr.onConfigChanged(upgradeGroupRules);

    // ── 7. Start hot reload monitor ──────────────────────────
    dice::HotReloadMonitor* hotReload = nullptr;
    bool hotReloadEnabled = configMgr.get<bool>("hot_reload/enabled", true);
    int  hotReloadDebounce = configMgr.get<int>("hot_reload/debounce_ms", 500);

    if (hotReloadEnabled) {
        hotReload = new dice::HotReloadMonitor();
        // Only watch config directory, NOT data/ (DB writes trigger unnecessary reloads)
        hotReload->start(configMgr.configPath(), hotReloadDebounce, [&configMgr](const std::string&) {
            configMgr.reload();  // writing_ guard inside will skip self-saves
            dice::utils::setTimezoneOffset(configMgr.get<int>(
                "server/timezone_minutes", (std::numeric_limits<int>::min)()));
        }, dice::ConfigManager::isConfigurationFile);

        DICE_LOG_DEBUG_M("配置", "配置热重载已开启，文件变更等待 {} 毫秒稳定后处理。", hotReloadDebounce);
    }

    // ── 8. Print banner and startup information ──────────────
    printBanner();
    printStartupInfo(configMgr, db, hotReload);

    // ── 8.5. Initialize adapter layer and command router ──────
    dice::crashdiag::setPhase("adapters+router");
    dice::AdapterManager adapterMgr(db);
    dice::DiceEngine engine(configMgr);
    dice::LocaleResolver localeResolver(db, configMgr);
    dice::CharacterCardStore cardStore(db);
    // 规则包（rules/*.json）的属性别名并入全局同义词表（P1：全局合并，行为同现状）。
    // 必须在开始服务前完成（canonical() 服务期无锁并发读）。
    {
        int packN = dice::CommandRouter::loadRulePacks("rules");
        packN += dice::CommandRouter::loadRulePacks("data/rules");
        int bundleN = dice::CommandRouter::loadRulePackBundles();   // data/rulepacks/<包>/
        // Under i18n so even older updaters deliver the new native profiles.
        packN += dice::CommandRouter::loadRulePacks("i18n/rules", {}, {}, true);
        int aliasN = dice::CommandRouter::loadModelTemplates();     // 规则 mod 的 model/*.xml 属性别名 → .st/.ra
        DICE_LOG_SUCCESS_M("规则包", "加载完成：{} 条规则、{} 个规则包、{} 个属性模板别名。", packN, bundleN, aliasN);
    }
    dice::CommandRouter::loadHelpFiles();   // 加载 data/help/*.md 帮助文档
    {   // AI 知识库：随包分发的文档切段 + 骰主录入的条目。
        size_t docN = dice::kb::KnowledgeBase::instance().loadDocs(std::filesystem::u8path(i18nDir) / "knowledge" / "docs.json");
        size_t entryN = dice::kb::KnowledgeBase::instance().loadEntries(std::filesystem::u8path("data/knowledge/entries.json"));
        DICE_LOG_INFO_M("AI 知识库", "已读取 {} 段文档、{} 条自定义条目。", docN, entryN);
    }
    dice::CommandRouter::loadHelpDocs();    // 加载 data/helpdoc/**/*.json 结构化帮助文档（海豹兼容+随包速查）
    dice::CardDeck cardDeck;
    cardDeck.setDiceEval([&engine](const std::string& e) {
        auto r = engine.roll(e);
        return r.ok() ? static_cast<long long>(r.modifiedTotal) : 0LL;
    });
    // Decks load from two places: bundled defaults in ./decks (shipped, replaced
    // on upgrade) and user decks in ./data/decks (uploads/edits — same-named user
    // decks override bundled ones). All persistent user data lives under data/.
    int deckCount = cardDeck.loadDir("decks");
    deckCount += cardDeck.loadDir("data/decks");
    DICE_LOG_SUCCESS_M("牌堆", "共 {} 个可用牌堆；本次从用户牌堆目录读取 {} 个。",
        cardDeck.deckCount(), deckCount);
    dice::CommandRouter cmdRouter(db, configMgr, engine, i18n, localeResolver,
        cardStore, cardDeck, adapterMgr);
    try {
        cmdRouter.feedbackCenter().open(db.path()+".feedback.db", [&cmdRouter](const auto& ticket, bool owner) {
            cmdRouter.feedbackNotification(ticket, owner);
        });
        // 官方反馈经由的骰娘：已连接的在前，其中填写了 BDC Key 的更靠前。
        cmdRouter.feedbackCenter().connect({
            [&configMgr, &adapterMgr] {
                std::vector<dice::feedback::Bot> bots;
                std::map<std::string, int> rank;
                const auto keys = dice::heart::reportingSettings(configMgr).keys;
                for (const auto& adapter : adapterMgr.allAdapters()) {
                    if (!adapter) continue;
                    std::string key;
                    if (const auto found = keys.find(adapter->id()); found != keys.end()) key = found->second;
                    if (!key.starts_with("bdc_") || key.find_first_of(" \t\r\n") != std::string::npos) key.clear();
                    rank[adapter->id()] = (adapter->isConnected() ? 0 : 2) + (key.empty() ? 1 : 0);
                    bots.push_back({adapter->id(), adapter->getLoginId(), adapter->platform(), key});
                }
                std::stable_sort(bots.begin(), bots.end(),
                    [&](const auto& a, const auto& b) { return rank[a.id] < rank[b.id]; });
                return bots;
            },
            [&adapterMgr](const std::string& id) {
                auto env = dice::feedback::hostEnvironment(dice::sysinfo::HistorySampler::instance().latest(),
                    static_cast<int64_t>(std::time(nullptr) - dice::utils::getStartupEpoch()));
                if (const auto adapter = adapterMgr.getAdapter(id)) {
                    env["adapter"] = adapter->platform();
                    env["adapterVersion"] = dice::feedback::hostdetail::clip(adapter->version(), 160);
                    env["adapterStatus"] = adapter->connectionStatus();
                }
                return env;
            },
            [] { return dice::feedback::recentLogs("data/logs/app", "data/logs"); },
        });
    } catch (...) { DICE_LOG_WARN("无法打开反馈数据库，意见反馈不可用"); }
    std::unique_ptr<dice::LiveLogService> liveLogs;
    try {
        liveLogs = std::make_unique<dice::LiveLogService>(db.logPath(), configMgr);
        cmdRouter.setLiveLogService(liveLogs.get());
    } catch (const std::exception& e) {
        DICE_LOG_WARN("实时云日志初始化失败：{}", e.what());
    }
    dice::ReplyManager replyManager(db, configMgr);
    replyManager.loadRules();

    // Causal rule engine — managers instantiated here, wired into the
    // message pipeline below (checked before regular ReplyManager).
    dice::CooldownManager cooldownMgr;
    dice::CounterStore counterStore(db);
    dice::CausalRuleManager causalMgr(db, configMgr, cooldownMgr, counterStore);
    causalMgr.loadRules();

    // Persona switching system
    dice::PersonaManager personaMgr(db, i18n, configMgr);
    personaMgr.loadStartupPersona();
    cmdRouter.setPersonaManager(&personaMgr);
    cmdRouter.setReplyManager(&replyManager);
    dice::image_resources::configureDocuments(imageResources, db, configMgr, i18n, personaMgr, replyManager, cardDeck);
    struct ImageResourceLifetime {
        std::shared_ptr<dice::image_resources::Service> service;
        ~ImageResourceLifetime() {
            service->waitForBackground();
            service->setDocuments({}, {});
            dice::image_resources::setDefault(nullptr);
        }
    } imageResourceLifetime{imageResources};
    const auto imageRecovery = imageResources->recoverOperations();
    for (const auto& warning : imageRecovery["warnings"]) DICE_LOG_WARN_M("文件管理", "{}", warning.get<std::string>());

    // 初始化 JS 插件子系统并从 plugins/js 加载插件。
    const auto pluginTimeout = std::chrono::milliseconds(std::clamp(
        configMgr.get<int>("dice/plugin_timeout_ms", 5000), 100, 60000));
    dice::JsPluginManager jsMod(pluginTimeout);
    jsMod.init();
    jsMod.setDeckDraw([&cardDeck](const std::string& name, bool /*shuffle*/) -> std::string {
        return cardDeck.has(name) ? cardDeck.drawFromDeck(name).value_or("") : std::string();
    });
    // 海豹写法的模板：JS 插件与自定义回复共用同一套求值，$m / $g 变量也是同一份。
    cmdRouter.setScriptVarStore([&jsMod](const std::string& key) -> std::optional<std::string> {
        const auto value = jsMod.kvGet(key, "\x01");
        return value == "\x01" ? std::nullopt : std::optional<std::string>(value);
    }, [&jsMod](const std::string& key, const std::string& value) { jsMod.kvSet(key, value); });
    jsMod.setScriptFormat([&cmdRouter](const dice::Message& message, const std::string& text,
            const std::map<std::string, std::string>& temps, std::map<std::string, std::string>& stored) -> std::optional<std::string> {
        if (!dice::CommandRouter::needsSealScript(text)) return std::nullopt;
        auto result = cmdRouter.renderSealText(message, text, temps);
        if (!result.ok) { DICE_LOG_WARN("插件的文字模板求值失败：{}", result.error); return std::nullopt; }
        stored = std::move(result.stored);
        return result.text;
    });
    jsMod.setDiceEval([&engine](const std::string& expr) -> std::string {
        if (expr.find_first_of("0123456789") == std::string::npos) return expr;   // {b}、{d} 是占位符，不是骰子
        auto r = engine.roll(expr);
        return r.ok() ? std::to_string(r.modifiedTotal) : expr;   // 求值失败则原样返回
    });
    // 全局 fetch → 走命令路由的受控 HTTP（外置API开关 + 白名单 + SSRF 防护）。
    jsMod.setHttpFetch([&cmdRouter](const std::string& method, const std::string& url,
                                    const std::string& headers, const std::string& body, int& status) {
        return cmdRouter.jsHttpFetch(method, url, headers, body, status, true);   // T8: JS fetch 默认放行（可配 js_fetch_strict 恢复拦截）
    });
    // 插件更新检测/下载（面板管理操作，免外置API开关，仅 SSRF 防护）。
    jsMod.setUpdateFetch([&cmdRouter](const std::string& url, int& status) {
        return cmdRouter.fetchPluginUrl(url, status);
    });
    auto jsCallbacks = std::make_shared<dice::BoundedExecutor>();
    auto pluginScheduler = [](const std::shared_ptr<dice::BoundedExecutor>& worker) {
        using Task = std::shared_ptr<std::function<void()>>;
        auto post = std::make_shared<std::function<void(double, Task, unsigned)>>();
        *post = [weak = std::weak_ptr<dice::BoundedExecutor>(worker),
                 again = std::weak_ptr<std::function<void(double, Task, unsigned)>>(post)](
                    double seconds, Task task, unsigned attempt) {
            drogon::app().getLoop()->runAfter(seconds, [weak, again, task, attempt]() {
                auto target = weak.lock();
                if (!target) return;
                const bool accepted = target->submit([again, task, attempt] {
                    if (!dice::runPluginCallback(*task)) return;
                    // 插件运行时正被其他任务占用：稍后重跑同一个回调。
                    if (attempt == 10) DICE_LOG_WARN("[插件] 延时任务多次等待插件运行时空闲，将继续重试。");
                    if (auto retry = again.lock()) (*retry)(dice::pluginBusyRetryDelay(attempt), task, attempt + 1);
                });
                if (!accepted) DICE_LOG_WARN("[plugin] background callback dropped: worker stopped or queue full");
            });
        };
        return [post](double seconds, std::function<void()> callback) {
            if (!std::isfinite(seconds)) throw std::invalid_argument("plugin timer delay must be finite");
            seconds = std::clamp(seconds, 0.0, 7.0 * 24 * 3600);
            (*post)(seconds, std::make_shared<std::function<void()>>(std::move(callback)), 0);
        };
    };
    jsMod.setScheduler(pluginScheduler(jsCallbacks));
    // 插件分群启停（地基）：JS 指令派发前问「该群是否启用此插件（按源文件）」。
    jsMod.setGroupGate([&cmdRouter](const std::string& platform, const std::string& group, const std::string& pluginId, const std::string& adapterId) {
        return cmdRouter.isPluginEnabledInGroup(platform, group, pluginId, adapterId);
    });
    jsMod.setEndpointProvider([&adapterMgr]() {
        std::vector<dice::JsPluginManager::EndpointInfo> result;
        for (const auto& adapter : adapterMgr.allAdapters()) {
            dice::JsPluginManager::EndpointInfo endpoint;
            endpoint.id = adapter->id();
            endpoint.nickname = adapter->getLoginName();
            endpoint.userId = adapter->getLoginId();
            dice::identity::SealAddress address{adapter->platform(), {}, {}};
            if (const auto qq = std::dynamic_pointer_cast<dice::QQOfficialAdapter>(adapter))
                address.bot = qq->displayQQ().empty() ? qq->appId() : qq->displayQQ();
            endpoint.transport = adapter->platform();
            endpoint.bot = address.bot;
            endpoint.platform = address.endpointPlatform();
            endpoint.protocolType = address.protocol();
            endpoint.userId = address.self(endpoint.userId);
            const std::string state = adapter->connectionStatus();
            endpoint.state = adapter->isConnected() ? 1
                : (state == "connecting" || state == "reconnecting") ? 2
                : (state == "failed" || state == "error" || state == "timeout") ? 3
                : 0;
            endpoint.enable = true;
            endpoint.groupNum = static_cast<int64_t>(adapter->getGroupList().size());
            result.push_back(std::move(endpoint));
        }
        return result;
    });
    jsMod.setGroupNameResolver([&adapterMgr](
            const std::string& platform, const std::string& groupId,
            const std::string& adapterId) {
        if (!adapterId.empty()) {
            if (auto adapter = adapterMgr.getAdapter(adapterId))
                return adapter->getGroupName(groupId);
        }
        for (const auto& adapter : adapterMgr.allAdapters())
            if (adapter->platform() == platform) return adapter->getGroupName(groupId);
        return std::string();
    });
    jsMod.setGroupSystemResolver([&cmdRouter](
            const std::string& platform, const std::string& groupId,
            const std::string& adapterId) {
        std::string system = cmdRouter.getGroupSettingFor(
            platform, groupId, "ruleSystem", adapterId);
        return system.empty() ? std::string("coc7") : system;
    });
    jsMod.setDiceSidesResolver([&cmdRouter](const dice::Message& message) {
        return cmdRouter.pluginDiceSides(message);
    });
    // 溯洄引用：牌堆里的 {词条} 若不是牌堆名，就查帮助词条并展开（#帮助/牌堆溯洄函数）。
    cardDeck.setHelpLookup([&cmdRouter](const std::string& name) { return cmdRouter.helpEntryContent(name); });
    // seal.vars ↔ 人物卡桥接：让海豹 gameSystem 插件用无$前缀属性名读写 .st 录入的卡。
    jsMod.setCardBridge(
        [&cmdRouter](const std::string& p, const std::string& u, const std::string& g, const std::string& a, long long& out) {
            return cmdRouter.jsCardGet(p, u, g, a, out);
        },
        [&cmdRouter](const std::string& p, const std::string& u, const std::string& g, const std::string& a, long long v) {
            cmdRouter.jsCardSet(p, u, g, a, v);
        });
    jsMod.setCardStrBridge(
        [&cmdRouter](const std::string& p, const std::string& u, const std::string& g, const std::string& a, std::string& out) {
            return cmdRouter.jsCardGetStr(p, u, g, a, out);
        });
    // seal.favor 与内置 .favor 共用玩家档案存储及成长规则。
    jsMod.setFavorBridge(
        [&cmdRouter](const std::string& p, const std::string& u) { return cmdRouter.pluginFavorGet(p, u); },
        [&cmdRouter](const std::string& p, const std::string& u, int v) { return cmdRouter.pluginFavorSet(p, u, v); },
        [&cmdRouter](const std::string& p, const std::string& u, int d) { return cmdRouter.pluginFavorAdd(p, u, d); },
        [&cmdRouter](const std::string& p, const std::string& u) { return cmdRouter.pluginFavorGrow(p, u); });
    jsMod.setMentionNameResolver([&cmdRouter](const dice::Message& msg, const std::string& uid) {
        return cmdRouter.pluginMentionName(msg, uid);
    });
    // 群名片解析器 —— JS 规则包读 msg.sender.card / ctx.player.name（显示名）。
    jsMod.setCardNameResolver([&adapterMgr](const std::string& platform, const std::string& groupId,
                                            const std::string& userId) -> std::string {
        if (groupId.empty() || userId.empty()) return "";
        for (auto& a : adapterMgr.allAdapters()) {
            if (a->platform() != platform || !a->isConnected()) continue;
            try {
                nlohmann::json ms = a->getMembers(groupId);
                for (auto& mm : ms) {
                    if (!mm.is_object() || !mm.contains("user_id")) continue;
                    std::string mid = mm["user_id"].is_string() ? mm["user_id"].get<std::string>()
                        : mm["user_id"].is_number() ? std::to_string(mm["user_id"].get<long long>()) : "";
                    if (mid == userId) return mm.value("card", std::string());
                }
            } catch (...) {}
            break;
        }
        return "";
    });
    // 日志暂停后 logOn=false，logCurName 保留到结束或清理。
    jsMod.setLogStateResolver([&cmdRouter](const dice::Message& message) {
        const auto setting = [&](const char* key) {
            return cmdRouter.getGroupSettingFor(message.platform, message.targetId, key, message.adapterId);
        };
        const std::string id = setting("activeLog");
        std::string name = setting("activeLogName");
        if (!id.empty() && name.empty()) name = "log" + id;
        return std::make_pair(!id.empty() && cmdRouter.groupFeatureEnabled(message, "log"), name);
    });
    jsMod.setPlayerNameResolver([&cmdRouter](const dice::Message& message) {
        return cmdRouter.replyNameOf(message);
    });
    // 计时器/异步回调里的 replyToSender → 通过对应平台适配器直接发出。
    jsMod.setIdentityResolver([&db, &adapterMgr](const std::string& platform, const std::string& adapterId,
                                               const std::string& raw, bool group, bool alias) -> std::string {
        const auto kind = group ? dice::identity::Kind::Group : dice::identity::Kind::User;
        auto& bindings = dice::identity::BindingStore::instance();
        if (alias) {
            const auto number = dice::identity::BindingStore::rawQQ(raw);
            const auto id = number != raw && dice::identity::BindingStore::isRealQQ(number)
                ? number : bindings.resolveUnion(db, raw, kind);
            if (id.empty()) return {};
            const auto adapter = adapterMgr.getAdapter(adapterId);
            if (!adapter || adapter->platform() != platform) return {};
            const auto qq = std::dynamic_pointer_cast<dice::QQOfficialAdapter>(adapter);
            const auto account = qq ? qq->appId() : adapterId;
            for (const auto& ep : bindings.endpoints(db, id, kind))
                if (ep.adapterType == platform && ep.adapterAccount == account) return id;
            return {};
        }
        if (platform == "qq_official") {
            const auto qq = std::dynamic_pointer_cast<dice::QQOfficialAdapter>(adapterMgr.getAdapter(adapterId));
            return qq ? bindings.publicForOfficial(db, qq->appId(), raw, kind) : std::string();
        }
        if (platform == "discord" || platform == "kook")
            return bindings.observeVirtual(db, platform, adapterId, raw, kind);
        return raw;
    });
    jsMod.setSender([&adapterMgr, &cmdRouter](const std::string& adapterId, const std::string& platform, bool isPrivate,
                                  const std::string& groupId, const std::string& userId, const std::string& text) {
        const auto a = adapterMgr.getAdapter(adapterId);
        if (!a || !a->isConnected() || a->platform() != platform) return;
        if (!isPrivate && (cmdRouter.isGroupDisabledFor(platform, groupId, adapterId)
            || !cmdRouter.isPluginAllowedInGroup(platform, groupId, adapterId))) return;
        if (isPrivate) a->sendPrivateMessage(userId, text);
        else a->sendGroupMessage(groupId, text);
    });
    jsMod.setGroupAdmin([&adapterMgr](const std::string& adapterId, const std::string& platform, const std::string& op,
                                      const std::string& groupId, const std::string& userId,
                                      int64_t num, const std::string& text) {
        const auto a = adapterMgr.getAdapter(adapterId);
        if (!a || !a->isConnected() || a->platform() != platform || groupId.empty() || userId.empty()) return;
        if (op == "ban") a->setGroupBan(groupId, userId, (int)num);
        else if (op == "kick") a->setGroupKick(groupId, userId);
        else if (op == "card") a->setGroupCard(groupId, userId, text);
    });
    jsMod.setGroupRequest([&adapterMgr](const std::string& adapterId, const std::string& platform,
                                        const std::string& flag, const std::string& subType,
                                        bool approve, const std::string& reason) {
        auto a = adapterMgr.getAdapter(adapterId);
        if (!a) {
            for (auto& cand : adapterMgr.allAdapters()) {
                if (cand->isConnected() && cand->platform() == platform) { a = cand; break; }
            }
        }
        if (!a) return;
        a->setGroupRequest(flag, subType.empty() ? "add" : subType, approve, reason);
        DICE_LOG_INFO_M("群管理", "事件： JS 插件{}入群申请 flag={} reason={}",
            approve ? "通过" : "拒绝", flag, reason);
    });
    jsMod.setFriendRequest([&adapterMgr](const std::string& adapterId, const std::string& platform,
                                         const std::string& flag, const std::string& reason) {
        auto a = adapterMgr.getAdapter(adapterId);
        if (!a) {
            for (auto& cand : adapterMgr.allAdapters()) {
                if (cand->isConnected() && cand->platform() == platform) { a = cand; break; }
            }
        }
        if (!a) return;
        a->setFriendRequest(flag, false);
        DICE_LOG_INFO_M("群管理", "事件： JS 插件拒绝好友申请 flag={} reason={}", flag, reason);
    });
    // 黑名单：seal.ban.addBan/addTrust/remove → 命令路由的黑白名单系统。
    jsMod.setBanOp([&cmdRouter](const std::string& op, const std::string& id, const std::string& reason) {
        cmdRouter.jsBanOp(op, id, reason);
    });
    // seal.ban.getList/getUser → 读我方黑白名单（rank: 黑名单 -30 / 白名单 +30，仿海豹 BanRankInfo）。
    jsMod.setBanQuery([&cmdRouter, &db, &adapterMgr](const std::string& op, const std::string& id) -> std::string {
        auto entryJson = [](const dice::BanlistRow& r, const std::string& address) {
            return nlohmann::json{{"id", address}, {"name", ""}, {"score", 0},
                {"rank", r.listType == 0 ? -30 : 30},
                {"reasons", nlohmann::json::array({r.reason})}, {"banTime", 0}};
        };
        auto& bindings = dice::identity::BindingStore::instance();
        nlohmann::json list = nlohmann::json::array();
        for (const auto& row : cmdRouter.banlistAll()) {
            const bool group = row.targetType == 1;
            const auto kind = group ? dice::identity::Kind::Group : dice::identity::Kind::User;
            const auto canonical = dice::identity::BindingStore::qualified(kind, row.targetId);
            if (op == "list") { list.push_back(entryJson(row, canonical)); continue; }
            if (row.targetId == id || canonical == id) return entryJson(row, id).dump();
            const std::string prefix = group ? "UnionID-Group:" : "UnionID:";
            if (id.starts_with(prefix) && bindings.resolveUnion(db, id.substr(prefix.size()), kind) == row.targetId)
                return entryJson(row, id).dump();
            for (const auto& ep : bindings.endpoints(db, row.targetId, kind)) {
                dice::identity::SealAddress addr{ep.adapterType, {}, {}};
                if (ep.adapterType == "qq_official") {
                    addr.bot = ep.adapterAccount;
                    for (const auto& adapter : adapterMgr.allAdapters()) {
                        const auto qq = std::dynamic_pointer_cast<dice::QQOfficialAdapter>(adapter);
                        if (qq && qq->appId() == ep.adapterAccount && !qq->displayQQ().empty()) { addr.bot = qq->displayQQ(); break; }
                    }
                }
                if (addr.id(ep.endpointId, group) == id) return entryJson(row, id).dump();
            }
        }
        if (op == "list") return list.dump();
        return "null";
    });
    // 规则包 data/rulepacks/<包>/js 附加加载（按群激活 gating）。
    { std::vector<std::string> luaDirs, jsDirs; dice::CommandRouter::packPluginDirs(luaDirs, jsDirs); jsMod.setExtraDirs(jsDirs); }
    // 插件目录优先 data/plugins/js（数据迁移），旧部署回退到根 plugins/js。
    dice::crashdiag::setPhase("js-plugins");
    jsMod.loadDir(std::filesystem::exists("data/plugins/js") ? "data/plugins/js" : "plugins/js");
    // JS 规则插件(seal.gameSystem)的属性模板：把模板原文交给 CommandRouter 解析（别名/衍生 → .st/.ra）。
    dice::CommandRouter::jsGameSystemTemplates() = jsMod.gameSystemTemplates();
    dice::CommandRouter::loadJsGameSystems();

    // 初始化 Lua 插件子系统：引擎、模块发现和核心 API。
    dice::LuaPluginManager luaMod(pluginTimeout);
    dice::LuaPluginManager::setCpathStrict(configMgr.get<bool>("dice/lua_cpath_strict", false));   // 兼容优先默认关
    luaMod.init();
    luaMod.setHelpLookup([&cmdRouter](const std::string& topic) {
        return cmdRouter.helpEntryContent(topic);
    });
    luaMod.setTemplateLookup([&cmdRouter, &adapterMgr](const std::string& key, const dice::LuaEventOrigin& origin) {
        dice::Message message;
        message.platform = origin.platform; message.adapterId = origin.adapterId;
        message.senderId = origin.userId; message.targetId = origin.groupId;
        message.type = origin.groupId.empty() ? dice::MessageType::kPrivate : dice::MessageType::kGroup;
        if (const auto adapter = adapterMgr.getAdapter(origin.adapterId)) message.selfId = adapter->getLoginId();
        return cmdRouter.templateContextValue(message, key);
    });
    luaMod.setTemplateLength([&cmdRouter](const std::string& key, const dice::LuaEventOrigin& origin) {
        dice::Message message;
        message.platform = origin.platform; message.adapterId = origin.adapterId;
        message.senderId = origin.userId; message.targetId = origin.groupId;
        message.type = origin.groupId.empty() ? dice::MessageType::kPrivate : dice::MessageType::kGroup;
        return cmdRouter.templateContextLength(message, key);
    });
    cmdRouter.setTemplateDirectory([&luaMod, &jsMod, &replyManager, &cmdRouter](const dice::Message& message, bool orders) {
        const auto group = message.type == dice::MessageType::kPrivate ? std::string() : message.targetId;
        auto result = replyManager.directoryTriggers({message.platform, group, message.senderId, message.adapterId}, orders);
        if (cmdRouter.isPluginAllowedInGroup(message.platform, group, message.adapterId)) {
            const auto legacy = luaMod.directoryTriggers({message.platform, message.adapterId, group, message.senderId, "", false}, orders);
            result.insert(result.end(), legacy.begin(), legacy.end());
            if (orders) for (const auto& command : jsMod.directoryTriggers(message))
                result.push_back(cmdRouter.templateCommandTrigger(command));
        }
        return result;
    });
    auto luaCallbacks = std::make_shared<dice::BoundedExecutor>();
    luaMod.setScheduler(pluginScheduler(luaCallbacks));
    luaMod.setDiceLookup([&cmdRouter](const std::string& user, const std::string&, const std::string&) { return cmdRouter.isDiceBot(user); });
    luaMod.setTrustLookup([&cmdRouter](const std::string& user, const std::string& group,
                                     const std::string& platform, const std::string& adapter, bool privateMessage) {
        dice::Message message;
        message.senderId = user; message.targetId = group; message.platform = platform; message.adapterId = adapter;
        message.type = privateMessage ? dice::MessageType::kPrivate : dice::MessageType::kGroup;
        if (cmdRouter.isBlocked(message) || cmdRouter.isGroupDisabled(message) || cmdRouter.isGroupLocked(message)) return -1;
        return cmdRouter.legacyTrustLevel(message);
    });
    luaMod.setReplyTypeGate([&cmdRouter](const std::string& platform, const std::string& group, const std::string& type, const std::string& adapter) {
        // Next's external mode deliberately disables built-ins only; preserve it.
        return type != "reply" || !cmdRouter.isReplyDisabledFor(platform, group, adapter);
    });
    luaMod.setRuleGate([&luaMod](const std::string&, const std::string& group,
                                 const std::string& user, const std::string& required,
                                 const std::string&) {
        if (group.empty() || user.empty()) return false;
        std::string scope = "game:" + group;
        const std::string session = luaMod.confGet(scope, "__session");
        if (!session.empty()) scope = "game:session:" + session;
        if (luaMod.confGet(scope, "__name").empty()) return false;
        nlohmann::json closed;
        const auto closedRaw = luaMod.confGet(scope, "__closed");
        if (!closedRaw.empty()) {
            if (!dice::legacy_conf::decode(closedRaw, closed)) closed = nlohmann::json::parse(closedRaw, nullptr, false);
            if (!closed.is_boolean() || closed != false) return false;
        }
        auto containsUser = [&](const char* key) {
            const auto raw = luaMod.confGet(scope, key);
            nlohmann::json values;
            if (!dice::legacy_conf::decode(raw, values)) values = nlohmann::json::parse(raw, nullptr, false);
            if (dice::legacy_conf::isSet(values)) values = nlohmann::json(values["values"]);
            if (!values.is_array()) return false;
            for (const auto& value : values) {
                if (value.is_string() && value.get<std::string>() == user) return true;
                if ((value.is_number_integer() || value.is_number_unsigned())
                    && std::to_string(value.get<long long>()) == user) return true;
            }
            return false;
        };
        std::string autoJoin = luaMod.confGet(scope, "auto_join");
        for (auto& c : autoJoin) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
        if (!containsUser("__pls") && !containsUser("__gms")
            && autoJoin != "1" && autoJoin != "true" && autoJoin != "on") return false;
        if (required.empty()) return true;
        const std::string active = luaMod.confGet(scope, "rule");
        auto lower = [](std::string value) {
            for (char& c : value) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
            return value;
        };
        const std::string activeLower = lower(active), requiredLower = lower(required);
        return activeLower == requiredLower
            || (activeLower.size() > requiredLower.size()
                && activeLower.rfind(requiredLower + "-", 0) == 0);
    });
    luaMod.setDeckDraw([&cardDeck](const std::string& name) -> std::string {
        return cardDeck.has(name) ? cardDeck.drawFromDeck(name).value_or("") : std::string();
    });
    luaMod.setSelfName(configMgr.get<std::string>("dice/self_name", std::string("\xe9\xaa\xb0\xe5\xa8\x98")));
    luaMod.setBotId(configMgr.get<std::string>("dice/self_qq", std::string()));   // getDiceQQ()
    luaMod.setSelfIdLookup([&adapterMgr](const std::string& platform, const std::string& adapterId) {
        if (!adapterId.empty()) {
            const auto adapter = adapterMgr.getAdapter(adapterId);
            return adapter && (platform.empty() || adapter->platform() == platform) ? adapter->getLoginId() : std::string();
        }
        std::string identity;
        bool found = false;
        for (const auto& adapter : adapterMgr.allAdapters()) if (adapter && adapter->platform() == platform) {
            if (found) return std::string(); // ambiguous account is not an identity
            identity = adapter->getLoginId(); found = true;
        }
        return identity;
    });
    jsMod.setSelfInfo(configMgr.get<std::string>("dice/self_qq", std::string()),
                      configMgr.get<std::string>("dice/self_name", std::string()));   // ctx.endPoint.userId/nickname
    // Lua getFavor/setFavor/addFavor/growFavor 直达内置好感度系统。
    luaMod.setFavorBridge(
        [&cmdRouter](const std::string& p, const std::string& u) { return cmdRouter.pluginFavorGet(p, u); },
        [&cmdRouter](const std::string& p, const std::string& u, int v) { return cmdRouter.pluginFavorSet(p, u, v); },
        [&cmdRouter](const std::string& p, const std::string& u, int d) { return cmdRouter.pluginFavorAdd(p, u, d); },
        [&cmdRouter](const std::string& p, const std::string& u) { return cmdRouter.pluginFavorGrow(p, u); });
    // Lua 插件可锁定人物卡，.st 的读写会遵守锁定状态。
    luaMod.setCardLock([&cardStore](const std::string& uid, const std::string& scope,
                                    const std::string& key, bool on) {
        return on ? cardStore.lockCard(uid, scope, key) : cardStore.unlockCard(uid, scope, key);
    });
    // 旧版 Lua 的 getPlayerCard* 与 .st/.pc 共用 CharacterCardStore：数字群号取该群绑定卡，
    // 字符串第二参数取同名卡。不要再落入 lua_mod.db 的插件私有 lua_card 表，否则 Lua 改卡
    // 与骰点/前端会形成两套互不可见的数据。
    luaMod.setPlayerCardBridge(
        [&cardStore, &cmdRouter](const std::string& uid, const std::string& selector, bool byName,
                                 const std::string& key, nlohmann::json& out) {
            if (uid.empty() || key.empty()) return false;
            const std::string card = byName ? selector : cardStore.boundCard(uid, selector);
            if (auto value = cardStore.getValueByName(uid, card, key)) { out = *value; return true; }
            // .st 的关联/表达式属性按群作用域保存；旧 Lua 读取普通属性失败后也会
            // 回退对应的 &属性 字段，因此活动卡场景返回原始表达式。
            if (!byName) {
                std::string expr;
                if (cmdRouter.jsCardGetStr("", uid, selector, key, expr)) { out = expr; return true; }
            }
            return false;
        },
        [&cardStore](const std::string& uid, const std::string& selector, bool byName,
                     const std::string& key, const nlohmann::json& value) {
            if (uid.empty() || key.empty()) return false;
            const std::string card = byName ? selector : cardStore.boundCard(uid, selector);
            if (key == "__Name") {
                if (!value.is_string()) return false;
                const std::string newName = value.get<std::string>();
                if (newName == card) return true;
                if (!cardStore.cardExists(uid, card) && !cardStore.createCard(uid, card)) return false;
                return cardStore.renameCard(uid, card, newName);
            }
            cardStore.setValueByName(uid, card, key, value);
            return true;
        },
        [&cardStore](const std::string& uid, const std::string& selector, bool byName,
                     const std::string& key, bool on) {
            if (uid.empty() || key.empty()) return false;
            const std::string card = byName ? selector : cardStore.boundCard(uid, selector);
            return on ? cardStore.lockCardByName(uid, card, key)
                      : cardStore.unlockCardByName(uid, card, key);
        },
        [&cardStore](const std::string& uid, const std::string& selector, bool byName,
                     const std::string& key) {
            if (uid.empty() || key.empty()) return false;
            return cardStore.cardLockedByName(uid, byName ? selector : cardStore.boundCard(uid, selector), key);
        });
    // 卡片模板中的 "js:" 值由 QuickJS 求值。
    cmdRouter.setJsEval([&jsMod](const std::string& script) { return jsMod.evalString(script); });
    // 旧 Dice! Lua 的 http.get/post 与原版一样可以访问公网和本机、内网服务；
    // js_fetch_strict=true 时改用外置 API 总开关与白名单。
    luaMod.setHttpFetch([&cmdRouter](const std::string& method, const std::string& url,
                                     const std::string& headers, const std::string& body, int& status) {
        return cmdRouter.jsHttpFetch(method, url, headers, body, status, true);
    });
    // .game 团务与 Lua msg.game/GameTable 同源存储（lua_mod.db conf "game:<gid>"）。
    cmdRouter.setGameConf({
        [&luaMod](const std::string& scope, const std::string& key) { return luaMod.confGet(scope, key); },
        [&luaMod](const std::string& scope, const std::string& key, const std::string& val) { luaMod.confSet(scope, key, val); },
        [&luaMod](const std::string& scope) { return luaMod.confAllOf(scope); },
        [&luaMod](const std::string& scope, const std::string& key, const std::string& val) {
            return luaMod.confSetBatch({{scope, key, val}});
        },
    });
    luaMod.setScopedDeckDraw([&cmdRouter](const std::string& platform, const std::string& adapterId,
            const std::string& group, const std::string& user, const std::string& name) {
        dice::Message message;
        message.platform = platform; message.adapterId = adapterId;
        message.senderId = user; message.targetId = group;
        message.type = group.empty() ? dice::MessageType::kPrivate : dice::MessageType::kGroup;
        return cmdRouter.legacyDrawDeck(message, name);
    });
    // pc:rollDice(expr) 连接到掷骰引擎。
    luaMod.setRoller([&engine](const std::string& expr, int defaultFace) {
        dice::LuaPluginManager::RollOut out;
        std::string e = expr.empty() ? ("1d" + std::to_string(defaultFace > 0 ? defaultFace : 100)) : expr;
        out.expr = e;
        auto r = engine.roll(e);
        if (r.ok()) {
            out.ok = true;
            out.sum = r.modifiedTotal;
            out.expansion = r.detail.empty() ? std::to_string(r.modifiedTotal) : r.detail;
        } else {
            out.err = r.error;
        }
        return out;
    });
    // 多平台会话定位：按群/用户档案反查其所属平台（OneBot/QQ官方/Discord/KOOK
    // 同时在线时，Lua sendMsg/eventMsg 不能盲取「第一个已连适配器」，会串平台）。
    auto resolveChatPlatform = [&db](const std::string& gid, const std::string& uid) -> std::string {
        namespace orm = sqlite_orm;
        auto* st = db.getStorage(); if (!st) return {};
        try {
            if (!gid.empty()) {
                auto rows = st->get_all<dice::GroupSettingRow>(orm::where(
                    orm::c(&dice::GroupSettingRow::groupId) == gid), orm::limit(1));
                if (!rows.empty()) return rows.front().platform;
            } else if (!uid.empty()) {
                auto rows = st->get_all<dice::PlayerProfileRow>(orm::where(
                    orm::c(&dice::PlayerProfileRow::userId) == uid), orm::limit(1));
                if (!rows.empty()) return rows.front().platform;
            }
        } catch (...) {}
        return {};
    };
    // askExtra(json) 透传 {action, params} 到平台扩展查询。
    // OneBot invokeAction（如 get_group_member_list）；不支持该动作的适配器
    // （QQ官方/Discord/KOOK 返回 null）跳过，继续问下一个，别让首位非 OneBot 断链。
    luaMod.setAskExtra([&adapterMgr](const std::string& dataJson) -> std::string {
        try {
            auto j = nlohmann::json::parse(dataJson, nullptr, false);
            if (!j.is_object() || !j.contains("action")) return {};
            std::string action = j.value("action", std::string());
            nlohmann::json params = j.contains("params") && j["params"].is_object()
                ? j["params"] : nlohmann::json::object();
            for (auto& a : adapterMgr.allAdapters()) {
                if (!a || !a->isConnected()) continue;
                auto resp = a->invokeAction(action, params);
                if (resp.is_object() && resp.contains("data") && !resp["data"].is_null())
                    return resp["data"].dump();
            }
        } catch (...) {}
        return {};
    });
    // Message/event/coroutine replies retain the triggering account. Do not
    // silently switch platform or bot when that account is disconnected.
    auto sendScopedLua = [&adapterMgr, &cmdRouter, resolveChatPlatform](
            const std::string& platform, const std::string& adapterId, const std::string& text,
            const std::string& gid, const std::string& uid) {
        auto send = [&](const dice::AdapterPtr& adapter) {
            if (!adapter || !adapter->isConnected()) return;
            if (!gid.empty() && (cmdRouter.isGroupDisabledFor(adapter->platform(), gid, adapter->id())
                || !cmdRouter.isPluginAllowedInGroup(adapter->platform(), gid, adapter->id()))) return;
            for (const auto& page : dice::message_break::split(text)) {
                if (!gid.empty()) adapter->sendGroupMessage(gid, page);
                else if (!uid.empty()) adapter->sendPrivateMessage(uid, page);
            }
        };
        if (!adapterId.empty()) {
            auto adapter = adapterMgr.getAdapter(adapterId);
            if (adapter && (platform.empty() || adapter->platform() == platform)) send(adapter);
            return;
        }
        const auto resolved = platform.empty() ? resolveChatPlatform(gid, uid) : platform;
        for (const auto& adapter : adapterMgr.allAdapters())
            if (adapter->isConnected() && (resolved.empty() || adapter->platform() == resolved)) { send(adapter); return; }
    };
    luaMod.setScopedSender(sendScopedLua);
    luaMod.setScopedAsyncReply(sendScopedLua);
    // ── 统一回复兜底链 ───────────────────────────────────────
    // JS插件指令 → Lua因果 → C++因果规则 → 自定义回复 → JS非指令钩子。
    // live 消息管线 / 戳一戳映射 / Lua eventMsg / 网页测试台四处共用。
    // 此前四处各手抄一份且互有出入（eventMsg 与测试台漏掉了因果规则引擎，
    // eventMsg 还漏了 JS 非指令钩子），统一后不再漂移。
    auto replyFallback = [&cmdRouter, &replyManager, &jsMod, &luaMod, &causalMgr](
            const dice::Message& m, std::string& replySrc, std::vector<dice::ProcessingSource>* sources = nullptr,
            bool* partial = nullptr) -> std::string {
        if (cmdRouter.lastShortcutHandled()) return {}; // Includes intentionally silent shortcut targets.
        std::string reply;
        const bool pv = m.type == dice::MessageType::kPrivate;
        const bool pluginsOn = cmdRouter.groupFeatureEnabled(m, "plugin");
        const bool repliesOn = cmdRouter.groupFeatureEnabled(m, "reply");
        const std::string nick = m.senderName.empty() ? m.senderId : m.senderName;
        // extra 可能是默认构造的 null json（poke/eventMsg/测试台自造的消息），
        // 对 null 调 .value() 会抛 type_error.306。
        const std::string card = m.extra.is_object() ? m.extra.value("card", std::string()) : std::string();
        // JS 插件指令（海豹兼容）优先于自定义回复。省略了空格的写法排在自定义回复之后，
        // 免得抢走骰主为「.抽卡十连」这类整句设的回复。
        std::string separated;
        if (pluginsOn && jsMod.ready()) {
            if (auto body = cmdRouter.commandBody(m.content); body && !body->empty()) {
                separated = separatedPluginCommand(jsMod, cmdRouter, m, *body);
                if (separated.empty()) {
                auto jr = jsMod.handle(m, *body, cmdRouter.jsPrivilegeLevel(m));
                if (partial && (jr.failed || jr.pending)) *partial = true;
                if (jr.matched && !jr.reply.empty()) { reply = jr.reply; replySrc = "plugin_command"; if (sources) *sources = jr.sources; }
                }
            }
        }
        // Lua 模块的因果回复。
        if (reply.empty() && pluginsOn && luaMod.ready()) {
            int trust = cmdRouter.legacyTrustLevel(m);
            auto lr = luaMod.dispatch(m.content, m.senderId, pv ? "" : m.targetId, nick, card, pv, trust, m.platform, m.adapterId);
            if (partial && (lr.failed || lr.pending)) *partial = true;
            // Legacy Lua modules often hard-code `.command` in msg_order or
            // reply prefixes. Retry only an otherwise-unmatched command using
            // that legacy spelling after CommandRouter has validated an
            // owner-configured prefix such as `>`.
            if (!lr.matched) if (auto body = cmdRouter.commandBody(m.content); body && !body->empty()) {
                const std::string legacy = "." + *body;
                if (legacy != m.content)
                    lr = luaMod.dispatch(legacy, m.senderId, pv ? "" : m.targetId, nick, card, pv, trust, m.platform, m.adapterId);
            }
            if (lr.matched) {
                replySrc = "plugin_command";
                if (sources) *sources = lr.sources;
                cmdRouter.markLegacyHandled(lr.sources, lr.failed || lr.pending);
                return lr.reply; // includes deliberate silence, side effects and suspended replies
            }
        }
        // C++ 因果规则（优先于普通自定义回复）。
        if (reply.empty() && repliesOn) {
            auto cr = causalMgr.matchAndExecute(m.content, m.senderId, pv ? "" : m.targetId, nick);
            if (cr.matched && !cr.reply.empty()) {
                // Build counter context for {counter:name} resolution in renderReply
                std::map<std::string, std::string> counterCtx;
                for (auto& cc : cr.counterChanges) counterCtx[cc.name] = std::to_string(cc.newValue);
                cmdRouter.setCounterContext(counterCtx);
                reply = cmdRouter.renderReplyWithGroups(m, cr.reply, cr.captures);
                cmdRouter.clearCounterContext();
                replySrc = "reply";
                if (sources) *sources = {{"因果规则", cr.ruleName, "", std::to_string(cr.ruleId)}};
            }
        }
        // 普通自定义回复（完整触发管线：匹配→范围→冷却→日限→概率）。
        if (reply.empty() && repliesOn) {
            dice::ReplyCtx rctx{m.platform, pv ? "" : m.targetId, m.senderId, m.adapterId};
            auto pk = replyManager.pickReply(m.content, rctx);
            if (pk.rule) {
                reply = cmdRouter.renderReply(m, replyManager.pickResult(*pk.rule),
                                              pk.rule->matchContent, pk.rule->matchType, pk.rule->legacyReferences, pk.rule->sealTemplate);
                if (!reply.empty()) {
                    replySrc = "reply";
                    if (sources) *sources = {{"高级回复", "规则 #" + std::to_string(pk.rule->id), "", pk.rule->matchContent}};
                }
            } else if (!pk.notice.empty()) {
                // 冷却/日限提示语（原版 cd@echo / 限额回复）。
                reply = cmdRouter.renderReply(m, pk.notice, "", dice::MatchType::kKeyword, pk.noticeLegacyReferences, pk.noticeSealTemplate);
                if (!reply.empty()) { replySrc = "reply"; if (sources) *sources = {{"高级回复", "冷却或限额提示", "", ""}}; }
            }
        }
        if (reply.empty() && !separated.empty()) {
            auto jr = jsMod.handle(m, separated, cmdRouter.jsPrivilegeLevel(m));
            if (partial && (jr.failed || jr.pending)) *partial = true;
            if (jr.matched && !jr.reply.empty()) { reply = jr.reply; replySrc = "plugin_command"; if (sources) *sources = jr.sources; }
        }
        // 仍无回复 → JS 插件的非指令消息钩子（自动回复 / 随机抓话等）。
        if (reply.empty() && pluginsOn && jsMod.ready()) {
            auto nc = jsMod.handleNonCommand(m, cmdRouter.jsPrivilegeLevel(m));
            if (nc.matched && !nc.reply.empty()) { reply = nc.reply; replySrc = "plugin"; if (sources) *sources = nc.sources; }
        }
        return reply;
    };

    // Lua 插件 eventMsg(text,gid,uid) 将 text 作为消息走完整回复管线。
    // 复用统一兜底链（内置指令→兜底链→applySelf→发送）。
    // 用线程局部深度计数防 eventMsg 递归风暴（eventMsg 的回复又触发 eventMsg）。
    luaMod.setEventMsg([&adapterMgr, &cmdRouter, &luaMod, replyFallback, resolveChatPlatform](
            const std::string& text, const std::string& gid, const std::string& uid) {
        const auto origin = luaMod.invocationOrigin();
        dice::LuaPluginManager::VirtualEventScope virtualScope(luaMod);
        dice::dispatchLegacyLuaEvent(adapterMgr, cmdRouter, origin, text, gid, uid, replyFallback, resolveChatPlatform);
    });
    // 插件分群启停（地基）：Lua mod 派发前问「该群是否启用此 mod」。
    luaMod.setGroupGate([&cmdRouter](const std::string& platform, const std::string& group, const std::string& pluginId, const std::string& adapterId) {
        return cmdRouter.isPluginEnabledInGroup(platform, group, pluginId, adapterId);
    });
    { std::vector<std::string> luaDirs, jsDirs; dice::CommandRouter::packPluginDirs(luaDirs, jsDirs); luaMod.setExtraDirs(luaDirs); }   // 规则包 lua 附加加载
    dice::crashdiag::setPhase("lua-mods");
    luaMod.loadDir("data/mod");   // 与 JS 规则插件共用 data/mod（Lua mod=目录，JS=文件）
    auto legacyGameScope = [&luaMod](const dice::Message& message) {
        std::string scope = "game:" + message.targetId;
        const auto session = luaMod.confGet(scope, "__session");
        if (!session.empty()) scope = "game:session:" + session;
        return scope;
    };
    cmdRouter.setLegacyLogEndHook([&luaMod, &cmdRouter, &db](const dice::Message& message, int logId) {
        if (!luaMod.hasHook("LogEnd") || !cmdRouter.groupFeatureEnabled(message, "plugin") || cmdRouter.isBlocked(message)
            || cmdRouter.isGroupDisabled(message)) return false;
        const std::filesystem::path directory("data/logs");
        const auto file = directory / ("legacy-log-" + std::to_string(logId) + ".txt");
        if (dice::legacy_model::linked("data") || dice::legacy_model::linked(directory) || dice::legacy_model::linked(file)) {
            DICE_LOG_WARN("LogEnd 导出路径含链接，已跳过旧模组钩子。"); return false;
        }
        std::error_code error; std::filesystem::create_directories(directory, error);
        if (error) return false;
        // nullptr prevents this compatibility export from publishing local images.
        const auto text = dice::logsvc::renderSealdice(db, logId, nullptr);
        std::ofstream output(file, std::ios::binary | std::ios::trunc); output.write(text.data(), static_cast<std::streamsize>(text.size()));
        if (!output) return false;
        output.close();
        auto* storage = db.getLogStorage();
        if (!storage) return false;
        const auto row = storage->get<dice::GameLogRow>(logId);
        const auto count = storage->count<dice::GameLogMessageRow>(sqlite_orm::where(sqlite_orm::c(&dice::GameLogMessageRow::logId) == logId));
        auto source = message;
        if (source.selfId.empty()) source.selfId = luaMod.botIdFor(message.platform, message.adapterId);
        auto context = dice::legacy_log::context(source, logId, row.name, file, count, std::time(nullptr));
        return luaMod.dispatchHook("LogEnd", context);
    });
    cmdRouter.setLegacyEventHook([&luaMod](const std::string& hook, const dice::Message& message, nlohmann::json& event) {
        if (!luaMod.ready() || !luaMod.hasHook(hook)) return false;
        const auto group = message.type == dice::MessageType::kPrivate ? std::string() : message.targetId;
        const nlohmann::json context = {{"platform", message.platform}, {"adapterId", message.adapterId}, {"uid", message.senderId},
            {"gid", group}, {"nick", message.senderName}, {"fromMsg", message.content}, {"fromUser", message.senderId},
            {"fromGroup", group}, {"msgid", message.id}, {"time", std::time(nullptr)}};
        event.update(context);
        return luaMod.dispatchHook(hook, event);
    });
    cmdRouter.setLegacyRuleHelp([&luaMod, legacyGameScope](const std::string& topic, const dice::Message& message) {
        return luaMod.ruleManual(topic, luaMod.confGet(legacyGameScope(message), "rule"));
    });
    cmdRouter.setLegacyMessageStage([&luaMod, &cmdRouter, legacyGameScope](const dice::Message& message) -> std::optional<std::string> {
        const bool privateMessage = message.type == dice::MessageType::kPrivate;
        const auto group = privateMessage ? std::string() : message.targetId;
        nlohmann::json context = {{"platform", message.platform}, {"adapterId", message.adapterId}, {"uid", message.senderId},
            {"gid", group}, {"nick", message.senderName}, {"fromMsg", message.content}, {"fromUser", message.senderId},
            {"fromGroup", group}, {"msgid", message.id}, {"time", std::time(nullptr)}};
        std::vector<dice::ProcessingSource> sources;
        if (luaMod.dispatchHook("Message", context, &sources)) {
            cmdRouter.rememberProcessingSources(std::move(sources));
            return context.contains("msg_reply") && context["msg_reply"].is_string() ? context["msg_reply"].get<std::string>() : std::string();
        }
        const auto scope = legacyGameScope(message);
        const auto tape = luaMod.confGet(scope, "tape"), rule = luaMod.confGet(scope, "rule");
        if (!privateMessage && !tape.empty() && !rule.empty() && luaMod.ruleGate_
            && luaMod.ruleGate_(message.platform, group, message.senderId, "", message.adapterId)) {
            auto result = luaMod.dispatchTape(rule, tape, context);
            if (result.matched) { cmdRouter.rememberProcessingSources(std::move(result.sources), result.failed); return result.reply; }
        }
        return std::nullopt;
    });
    cmdRouter.setPluginCommandClaim([&jsMod, &luaMod, &cmdRouter](
            const dice::Message& message, const std::string& commandBody) {
        std::string word = commandBody;
        if (auto sp = word.find_first_of(" \t"); sp != std::string::npos) word.resize(sp);
        if (word.empty() || dice::plugin_command_priority::isReservedCoreCommand(word)
            || cmdRouter.isLegacyTextCommandName(word)) return false;
        if (jsMod.ready() && jsMod.hasCommand(message, word)) return true;
        if (!separatedPluginCommand(jsMod, cmdRouter, message, commandBody).empty()) return true;
        if (!luaMod.ready()) return false;
        const bool isPrivate = message.type == dice::MessageType::kPrivate;
        const std::string gid = isPrivate ? std::string() : message.targetId;
        const std::string nick = message.senderName.empty() ? message.senderId : message.senderName;
        const std::string card = message.extra.is_object()
            ? message.extra.value("card", std::string()) : std::string();
        const int trust = cmdRouter.legacyTrustLevel(message);
        return luaMod.hasCommandTrigger(word, message.senderId, gid, nick, card,
                                        isPrivate, trust, message.platform, message.adapterId)
            || luaMod.hasCommandTrigger("." + word, message.senderId, gid, nick, card,
                                        isPrivate, trust, message.platform, message.adapterId);
    });
    cmdRouter.setLuaTaskBridge(
        [&luaMod](const std::string& name) { return luaMod.hasTask(name); },
        [&luaMod](const std::string& name, std::string* error) { return luaMod.runTask(name, error); });
    // Shortcut targets have already passed CommandRouter's target gates. Only
    // invoke actual plugin commands here, never ordinary chat/AI reply rules.
    cmdRouter.setShortcutPluginBridge([&cmdRouter, &jsMod, &luaMod](
            const dice::Message& message, const std::string& body) -> std::optional<std::string> {
        if (cmdRouter.isBlocked(message) || cmdRouter.isGroupLocked(message) ||
            !cmdRouter.groupFeatureEnabled(message, "plugin")) return std::nullopt;
        std::string word = body.substr(0, body.find_first_of(" \t"));
        if (dice::plugin_command_priority::isReservedCoreCommand(word) || cmdRouter.isLegacyTextCommandName(word))
            return std::nullopt;
        const std::string separated = separatedPluginCommand(jsMod, cmdRouter, message, body);
        if (jsMod.ready() && (!separated.empty() || jsMod.hasCommand(message, word))) {
            auto result = jsMod.handle(message, separated.empty() ? body : separated, cmdRouter.jsPrivilegeLevel(message));
            if (result.matched) { cmdRouter.rememberProcessingSources(result.sources, result.failed || result.pending); return result.reply; }
        }
        if (!luaMod.ready()) return std::nullopt;
        const bool pv = message.type == dice::MessageType::kPrivate;
        const auto group = pv ? std::string() : message.targetId;
        const auto nick = message.senderName.empty() ? message.senderId : message.senderName;
        const auto card = message.extra.is_object() ? message.extra.value("card", std::string()) : std::string();
        const int trust = cmdRouter.legacyTrustLevel(message);
        if (!luaMod.hasCommandTrigger(word, message.senderId, group, nick, card, pv, trust, message.platform, message.adapterId) &&
            !luaMod.hasCommandTrigger("." + word, message.senderId, group, nick, card, pv, trust, message.platform, message.adapterId))
            return std::nullopt;
        auto result = luaMod.dispatch(message.content, message.senderId, group, nick, card, pv, trust, message.platform, message.adapterId);
        if (!result.matched && message.content != "." + body)
            result = luaMod.dispatch("." + body, message.senderId, group, nick, card, pv, trust, message.platform, message.adapterId);
        if (result.matched) cmdRouter.rememberProcessingSources(result.sources, result.failed || result.pending);
        return result.matched ? std::optional<std::string>(result.reply) : std::nullopt;
    });
    // WebUI 定时任务的「执行插件指令」：构造一个最低权限的虚拟消息，
    // 只进入 JS/Lua 插件指令层，不把定时任务扩大成内置管理指令后门。
    cmdRouter.setScheduledPluginCommandBridge(
        [&adapterMgr, &cmdRouter, &jsMod, &luaMod](
            const std::string& adapterId, const std::string& platform,
            const std::string& targetType, const std::string& targetId,
            const std::string& command, std::string* error) -> bool {
            dice::LuaPluginManager::VirtualEventScope scheduledScope(luaMod);
            dice::AdapterPtr adapter;
            if (!adapterId.empty()) {
                auto candidate = adapterMgr.getAdapter(adapterId);
                if (candidate && candidate->isConnected()) adapter = candidate;
            } else {
                for (auto& candidate : adapterMgr.allAdapters()) {
                    if (!candidate || !candidate->isConnected()) continue;
                    if (platform.empty() || candidate->platform() == platform) { adapter = candidate; break; }
                }
            }
            if (!adapter || targetId.empty()) {
                if (error) *error = "target adapter is not connected or target is empty";
                return false;
            }

            dice::Message message;
            message.platform = adapter->platform();
            message.adapterId = adapter->id();
            message.selfId = adapter->getLoginId();
            message.senderId = !message.selfId.empty() ? message.selfId
                : (targetType == "private" ? targetId : std::string("0"));
            message.senderName = adapter->getLoginName();
            if (message.senderName.empty()) message.senderName = message.senderId;
            message.targetId = targetId;
            message.type = targetType == "private"
                ? dice::MessageType::kPrivate : dice::MessageType::kGroup;
            message.content = command;
            message.rawContent = command;
            message.displayContent = command;

            if (cmdRouter.isGroupDisabled(message) || !cmdRouter.groupFeatureEnabled(message, "plugin")) {
                if (error) *error = "group bot or plugins are disabled";
                return false;
            }
            bool matched = false;
            std::string reply;
            std::vector<dice::ProcessingSource> sources;
            auto origin = dice::notice::messageOrigin(message, adapterMgr);
            origin.entry = "定时任务调用插件指令";
            if (message.type == dice::MessageType::kPrivate) {origin.targetId=targetId;origin.targetType="user";}
            origin.userId.clear(); origin.userName.clear();
            dice::ProcessingScope scheduleScope(dice::ProcessingContext{{}, "定时任务调用插件指令：" + command, "正在执行", origin});
            if (jsMod.ready()) {
                if (auto body = cmdRouter.commandBody(command); body && !body->empty()) {
                    const auto separated = separatedPluginCommand(jsMod, cmdRouter, message, *body);
                    auto result = jsMod.handle(message, separated.empty() ? *body : separated, 0);
                    matched = result.matched;
                    reply = result.reply;
                    sources = result.sources;
                }
            }
            if (!matched && luaMod.ready()) {
                const bool isPrivate = message.type == dice::MessageType::kPrivate;
                auto result = luaMod.dispatch(command, message.senderId,
                    isPrivate ? "" : targetId, message.senderName, "", isPrivate, 0, message.platform, message.adapterId);
                if (!result.matched) {
                    if (auto body = cmdRouter.commandBody(command); body && !body->empty()) {
                        const std::string legacy = "." + *body;
                        if (legacy != command)
                            result = luaMod.dispatch(legacy, message.senderId,
                                isPrivate ? "" : targetId, message.senderName, "", isPrivate, 0, message.platform, message.adapterId);
                    }
                }
                matched = result.matched;
                reply = result.reply;
                sources = result.sources;
            }
            if (!matched) {
                if (error) *error = "no enabled JS/Lua plugin matched the command";
                return false;
            }
            if (!reply.empty()) {
                reply = cmdRouter.applySelf(message, reply);
                dice::ProcessingScope completedScope(dice::ProcessingContext{sources,
                    "定时任务调用插件指令：" + command, "插件指令处理完成，生成 1 条回复"});
                if (targetType == "private") adapter->sendPrivateMessage(targetId, reply);
                else adapter->sendGroupMessageCQ(targetId, reply);
            }
            return true;
        });

    // 把 JS 插件 cmd.help + Lua mod descriptor.helpdoc 喂给 .help 帮助系统
    //（解耦：router 不直接依赖各引擎）。
    cmdRouter.setHelpProvider([&jsMod]() {
        std::vector<std::pair<std::string, std::string>> v;
        for (auto& ch : jsMod.commandHelps()) if (!ch.help.empty()) v.push_back({ch.name, ch.help});
        return v;
    });
    cmdRouter.setLegacyModHelpProvider([&luaMod]() {
        std::vector<std::pair<std::string, std::string>> v;
        for (auto& h : luaMod.helpEntries()) if (!h.text.empty()) v.push_back({h.topic, h.text});
        return v;
    }, [&luaMod](const std::string& topic, const dice::Message& message) {
        const auto group = message.type == dice::MessageType::kPrivate ? std::string() : message.targetId;
        const auto nick = message.senderName.empty() ? message.senderId : message.senderName;
        const auto card = message.extra.is_object() && message.extra.contains("card") && message.extra["card"].is_string()
            ? message.extra["card"].get<std::string>() : std::string();
        return luaMod.formatHelpTopic(topic, {{"uid",message.senderId},{"user",message.senderId},
            {"fromQQ",message.senderId},{"fromUser",message.senderId},{"gid",group},{"grp",group},
            {"fromGroup",group},{"platform",message.platform},{"adapterId",message.adapterId},
            {"nick",nick},{"pc",nick},{"card",card},{"fromMsg",message.content}},
            dice::LuaEventOrigin{message.platform, message.adapterId, group, message.senderId, "", true});
    });

    // .plugin 指令的插件清单（lua mods + js 插件），与 /api/groups/plugins 同源。
    cmdRouter.setPluginProvider([&jsMod, &luaMod]() {
        std::vector<dice::CommandRouter::PluginEntry> v;
        for (auto& m : luaMod.mods())
            v.push_back({"lua:" + m.name, m.title.empty() ? m.name : m.title, "lua", m.enabled});
        for (auto& p : jsMod.listAll()) {
            std::string file = p.file;
            const std::string sfx = ".disabled";
            if (file.size() > sfx.size() && file.substr(file.size() - sfx.size()) == sfx)
                file = file.substr(0, file.size() - sfx.size());
            v.push_back({"js:" + file, p.name.empty() ? file : p.name, "js", p.enabled});
        }
        return v;
    });
    // `.mod` 保持原版 Dice! 的全局模组语义；SeaDice JS 插件仍由 `.plugin`
    // 和 WebUI 插件页管理，不能混进旧 Mod 命名空间。
    cmdRouter.setModProvider(
        [&luaMod]() {
            std::vector<dice::CommandRouter::ModEntry> out;
            for (const auto& m : luaMod.mods()) out.push_back({
                m.name, m.title, m.author, m.version, m.brief, m.enabled,
                m.singleFile, m.ruleCompat, m.replies, m.scripts, m.events});
            return out;
        },
        [&luaMod](const std::string& action, const std::string& name, std::string& error) {
            auto reload = [&]() {
                luaMod.reload();
                // model/*.xml 与 Lua 回复同属旧 Dice! Mod；启停/删除后同步刷新别名与派生值。
                dice::CommandRouter::reloadRulePacks({"rules", "data/rules"});
            };
            if (action == "reload") { reload(); return true; }
            if (action == "delete") {
                if (!luaMod.deleteMod(name)) { error = "mod not found or delete failed"; return false; }
                reload(); return true;
            }
            if (action == "on" || action == "off") {
                if (!luaMod.setModEnabled(name, action == "on")) { error = "mod not found or rename failed"; return false; }
                reload(); return true;
            }
            error = "unsupported action";
            return false;
        });

    // 智能化阶段D：AI 工具执行器工厂 —— 给定一条消息，返回一个 ToolExec 回调，能真的
    // 掷骰（骰子引擎）/抽牌（牌堆）/查属性（发送者人物卡）。供 AI 对话 function-calling 用。
    // AI 知识库检索（见 service/knowledge_search.h）。
    auto kbSearch = [&configMgr, &cmdRouter](const dice::Message& m, const std::string& query,
                                              std::optional<dice::kb::Options> override = std::nullopt) {
        // 去掉对话的触发关键词（如骰娘的名字），它们只是用来叫骰娘，不是问题内容。
        std::string q = query;
        auto chatConf = dice::aichat::conf(configMgr);
        if (chatConf.contains("keywords") && chatConf["keywords"].is_array())
            for (auto& kw : chatConf["keywords"]) {
                if (!kw.is_string() || kw.get<std::string>().empty()) continue;
                const std::string k = kw.get<std::string>();
                for (size_t at; (at = q.find(k)) != std::string::npos;) q.replace(at, k.size(), " ");
            }
        return dice::kb::searchFor(configMgr, cmdRouter, cmdRouter.localeOf(m), q, override);
    };

    auto makeAiTool = [&cardDeck, &cmdRouter, &configMgr, kbSearch](dice::Message m) -> dice::aitools::ToolExec {
        return [&cardDeck, &cmdRouter, &configMgr, kbSearch, m](const std::string& tn, const nlohmann::json& ta) -> std::string {
            if (tn == "roll_dice") {
                std::string expr = ta.value("expression", std::string("d100"));
                return cmdRouter.rollExpressionForAi(m, expr);
            }
            if (tn == "draw_deck") {
                std::string dn = ta.value("name", std::string());
                auto d = cardDeck.drawFromDeck(dn);
                return d ? *d : (std::string("\xe6\xb2\xa1\xe6\x9c\x89\xe7\x89\x8c\xe5\xa0\x86\xef\xbc\x9a") + dn);  // 没有牌堆：
            }
            if (tn == "get_attr") {
                std::string an = ta.value("name", std::string());
                dice::Message mm = m;
                auto v = cmdRouter.aiGetAttr(mm, an);
                return v ? (an + "=" + std::to_string(*v))
                         : (std::string("\xe4\xba\xba\xe7\x89\xa9\xe5\x8d\xa1\xe6\x97\xa0\xe6\xad\xa4\xe5\xb1\x9e\xe6\x80\xa7\xef\xbc\x9a") + an);  // 人物卡无此属性：
            }
            // AI 深化：写卡 —— 改发送者本人卡的一个属性（绝对值或 +/- 相对增减）。
            if (tn == "set_attr") {
                std::string an = ta.value("name", std::string());
                std::string vs;
                if (ta.contains("value")) { auto& jv = ta["value"]; vs = jv.is_string() ? jv.get<std::string>() : jv.dump(); }
                if (an.empty() || vs.empty()) return "(\xe7\xbc\xba\xe5\xb0\x91\xe5\xb1\x9e\xe6\x80\xa7\xe5\x90\x8d\xe6\x88\x96\xe5\x80\xbc)";  // (缺少属性名或值)
                dice::Message mm = m;
                bool rel = (vs[0] == '+' || vs[0] == '-');
                int val = 0; try { val = std::stoi(vs); } catch (...) { return std::string("(\xe6\x97\xa0\xe6\x95\x88\xe7\x9a\x84\xe5\x80\xbc: ") + vs + ")"; }  // (无效的值)
                int oldv = cmdRouter.aiGetAttr(mm, an).value_or(0);
                int newv = rel ? (oldv + val) : val;
                if (!cmdRouter.aiSetAttr(mm, an, newv)) return std::string("(\xe6\x97\xa0\xe6\xb3\x95\xe8\xae\xbe\xe7\xbd\xae): ") + an;  // (无法设置)
                if (rel) return an + "\xef\xbc\x9a" + std::to_string(oldv) + " \xe2\x86\x92 " + std::to_string(newv);  // 属性：old → new
                return an + " \xe5\xb7\xb2\xe8\xae\xbe\xe4\xb8\xba " + std::to_string(newv);  // 已设为 N
            }
            // 执行任意指令 / 帮助搜索 —— 以发送者身份走 command_router，权限=该用户。
            // 知识库开启时，search_help 改查知识库（帮助、文档、骰主资料），阈值放宽、多给几条。
            if (tn == "search_help" && dice::kb::enabled(configMgr)) {
                std::string q = ta.value("query", std::string());
                if (q.empty()) return std::string("(\xe7\xa9\xba\xe6\x9f\xa5\xe8\xaf\xa2)");  // (空查询)
                auto opt = dice::kb::optionsFrom(dice::kb::conf(configMgr));
                opt.minScore = std::max(0.2, opt.minScore - 0.15);
                opt.topK = std::max(opt.topK, 4);
                auto res = kbSearch(m, q, opt);
                if (res.hits.empty()) return std::string("(\xe6\xb2\xa1\xe6\x9c\x89\xe6\x89\xbe\xe5\x88\xb0\xe7\x9b\xb8\xe5\x85\xb3\xe8\xb5\x84\xe6\x96\x99)");  // (没有找到相关资料)
                return dice::kb::KnowledgeBase::buildContext(res.hits, opt.maxChars * 2);
            }
            if (tn == "run_command" || tn == "search_help") {
                std::string cmd = (tn == "search_help")
                    ? (".helpdoc " + ta.value("query", std::string()))
                    : ta.value("command", std::string());
                if (cmd.empty()) return "(\xe7\xa9\xba\xe6\x8c\x87\xe4\xbb\xa4)";  // (空指令)
                unsigned char f0 = (unsigned char)cmd[0];
                if (f0 != '.' && f0 != '!' && f0 != 0xE3 && f0 != 0xEF) cmd = "." + cmd;  // 补默认前缀（. 。 ! ！）
                dice::Message cm = m;
                cm.content = cmd; cm.rawContent = cmd; cm.displayContent = cmd;
                dice::CommandRouter::ReplyContext toolContext{cm};
                std::string rep = cmdRouter.handleMessage(toolContext);
                rep = cmdRouter.finalizeReply(cm, toolContext.subject(), std::move(rep), dice::ContentFormat::kPlainText);
                return rep.empty()
                    ? std::string("(\xe8\xaf\xa5\xe6\x8c\x87\xe4\xbb\xa4\xe6\x97\xa0\xe8\xbe\x93\xe5\x87\xba)")  // (该指令无输出)
                    : rep;
            }
            return std::string("(unknown tool: ") + tn + ")";
        };
    };

    auto deferredCallbacks = std::make_shared<dice::BoundedExecutor>(256);
    dice::DeferredReplyQueue deferredReplies(pluginScheduler(deferredCallbacks));

    // Wire: incoming messages → command router; if no command matched, fall back
    // to the custom-reply word library; then send via the originating adapter.
    dice::aichat::ConversationTurns turns([](auto due, auto work) {
        return dice::aiwork::Worker::instance().postAt(due, std::move(work));
    });
    // 模拟聊天窗口：内存实时窗口 + chat.db（带 msgId，供撤回标注与保留期管理）。
    // 普通入站消息和「只记录」的骰娘自身消息（在其他客户端发的）共用。
    auto recordChatWindow = [&db, &configMgr, &cmdRouter](const dice::Message& msg) {
        // 骰娘账号自己发的私聊，对话对象在 targetId（senderId 是骰娘自己）。
        std::string chatScope = msg.type == dice::MessageType::kPrivate
            ? "private:" + (msg.fromSelf ? msg.targetId : msg.senderId) : msg.targetId;
        std::string key = msg.platform + ":" + chatScope;
        // 喂 CQ 原文(msg.rawContent，含 [CQ:image,file=URL])给模拟聊天，前端据此渲染真图片；
        // content 是去掉 CQ 的纯指令文本(无图)，rawContent 才保留图片链接。带 userId 作头像/标识。
        std::string chatContent = !msg.rawContent.empty() ? msg.rawContent
            : (msg.displayContent.empty() ? msg.content : msg.displayContent);
        if (msg.extra.is_object()) {
            const auto quote = msg.extra.find("quoted_message_id");
            if (quote != msg.extra.end() && quote->is_string()) {
                const auto& id = quote->get_ref<const std::string&>();
                if (!id.empty() && id.find_first_of("[]&, \t\r\n") == std::string::npos &&
                    dice::chat_history::replyId(chatContent).empty())
                    chatContent.insert(0, "[CQ:reply,id=" + id + "]");
            }
        }
        dice::GroupChatLog::instance().add(key,
            msg.senderName.empty() ? msg.senderId : msg.senderName, msg.senderId,
            chatContent, msg.fromSelf, msg.id, msg.adapterId);
        // 骰娘回复/广播的模拟聊天与 chat.db 写入移到 finishReply（定稿后）。
        // 保存聊天记录时同步持久化到 chat.db（带 msgId，供撤回标注与保留期管理）。
        auto* chatStore = dice::chat_persistence::enabledFor(
            configMgr, cmdRouter, msg.platform, msg.adapterId, chatScope) ? db.getChatStorage() : nullptr;
        if (auto* cst = chatStore) {
            try {
                int64_t now = static_cast<int64_t>(std::time(nullptr));
                dice::ChatMsgRow rin;
                rin.platform = msg.platform; rin.adapterId = msg.adapterId; rin.groupId = chatScope; rin.msgId = msg.id;
                rin.userId = msg.senderId;
                // 群员显示群名片(群昵称)优先，其次 QQ 昵称，最后 QQ 号。
                std::string sndCard = (msg.extra.contains("card") && msg.extra["card"].is_string())
                                    ? msg.extra["card"].get<std::string>() : std::string();
                rin.sender = !sndCard.empty() ? sndCard
                           : (msg.senderName.empty() ? msg.senderId : msg.senderName);
                rin.content = chatContent; rin.self = msg.fromSelf ? 1 : 0; rin.time = now;
                int64_t inId = cst->insert(rin);
                // 入站消息若含远端(NTQQ)图片，趁 rkey 新鲜后台下载到本地并
                // 回写行内容为 /api/chat/images/<名>（避免网页直连 QQ 图床 400 裂开）。
                if (inId > 0 && dice::chatimg::hasRemoteImage(chatContent)) {
                    std::string cap = chatContent;
                    std::thread([&db, inId, cap]() {
                        try {
                            std::string local = dice::chatimg::localize(cap);
                            if (local == cap) return;
                            if (auto* c = db.getChatStorage()) {
                                auto row = c->get<dice::ChatMsgRow>(inId); row.content = local; c->update(row);
                            }
                        } catch (...) { DICE_LOG_EXCEPTION("chat image localization or database update"); }
                    }).detach();
                }
            } catch (...) { DICE_LOG_EXCEPTION("incoming chat message database write"); }
        }
    };
    auto processMessage = [&turns, &adapterMgr, &cmdRouter, &jsMod, &luaMod, &db, &configMgr, &engine, &cardDeck, &makeAiTool, &i18n, &deferredReplies, replyFallback, kbSearch, recordChatWindow](const dice::Message& msg) {
        dice::safe_template::Delay requestedDelay;
        dice::safe_template::DelayScope delayScope(&requestedDelay);
        dice::I18n::TemplateContextScope templateScope(
            [&](const std::string& key) { return cmdRouter.templateContextValue(msg, key); },
            [&](const std::string& key) { return cmdRouter.templateContextLength(msg, key); });
        // Multi-bot群: a known dice bot always wins over @-as-argument and JS
        // plugin exceptions.  Otherwise retain the plugin @-argument exception.
        if (cmdRouter.mentionsOtherKnownDiceBot(msg)) return;
        if (cmdRouter.isForAnotherBot(msg) && !pluginCommandMatches(jsMod, luaMod, cmdRouter, msg)) {
            // A player answering the original asker can settle a pending turn without triggering ours.
            if (!msg.fromSelf && msg.type == dice::MessageType::kGroup) turns.observe(msg, [&] {
                if (cmdRouter.commandBody(msg.content) || cmdRouter.isBlocked(msg)) return std::string();
                return dice::aichat::truncateChars(dice::aichat::cleanForAi(configMgr, msg.content), 240);
            });
            return;
        }
        // Black/white-list: ignore blacklisted users/groups (and non-whitelisted in whitelist mode).
        if (auto license = cmdRouter.handleGroupAuthorization(msg)) {
            if (!license->empty()) if (auto adapter = adapterMgr.getAdapter(msg.adapterId))
                adapter->sendReply(msg, *license);
            return; // Only the literal authorization command; no plugin/AI fallback.
        }
        if (cmdRouter.isBlocked(msg)) return;
        if (cmdRouter.isIdentityEmailCommand(msg)) {
            const auto reply = cmdRouter.handleMessage(msg);
            if (!reply.empty()) if (auto adapter = adapterMgr.getAdapter(msg.adapterId))
                adapter->sendReply(msg, reply);
            return; // Never expose the code to plugins, AI, simulated chat or transcripts.
        }
        // 群自动化：消息命中「自动踢出/禁言」关键字则执行并跳过后续处理。
        {
            std::string act = cmdRouter.applyGroupAutoModeration(msg);
            if (!act.empty()) {
                DICE_LOG_INFO_M("群管理", "事件： 群 {} 自动{} 用户 {}（命中关键字）", msg.targetId,
                              act == "kick" ? "踢出" : "禁言", msg.senderId);
                return;
            }
        }
        bool disabled = cmdRouter.isGroupDisabled(msg);
        // .bot off is bypassed only by an explicit @ to us; a hard web-admin lock
        // remains absolute. This also lets @-addressed plugin commands reach their
        // normal fallback path when no built-in command matched.
        bool forcedByAt = cmdRouter.listenAtWhenOff(msg)
            && dice::CommandRouter::isAtSelf(msg) && !cmdRouter.isGroupLocked(msg);
        // Only real incoming messages can submit tickets. Avoid sending reports to plugins or AI.
        if (auto feedback = cmdRouter.liveFeedback(msg, !disabled || forcedByAt)) {
            if (!feedback->empty()) if (auto adapter=adapterMgr.getAdapter(msg.adapterId))
                adapter->sendReply(msg,*feedback);
            return;
        }
        dice::JsPluginManager::Result receivedHook;
        if (jsMod.ready() && (!disabled || forcedByAt))
            receivedHook = jsMod.handleMessageReceived(msg, cmdRouter.jsPrivilegeLevel(msg));

        dice::ContentFormat preferredReplyFormat = dice::ContentFormat::kPlainText;
        dice::PresentationStyle replyStyle = dice::PresentationStyle::kTraditional;
        const bool forcePlainText = cmdRouter.conversationPlainText(msg) || cmdRouter.isTextControl(msg);
        if (auto sourceAdapter = adapterMgr.getAdapter(msg.adapterId)) {
            preferredReplyFormat = sourceAdapter->preferredReplyFormat(msg);
            replyStyle = sourceAdapter->effectivePresentationStyle();
        }
        if (forcePlainText) preferredReplyFormat = dice::ContentFormat::kPlainText;
        dice::I18n::beginOutboundCapture(preferredReplyFormat, replyStyle);
        std::string reply;
        dice::CommandRouter::ReplyContext replyContext{msg};
        nlohmann::json commandInfo;   // 掷骰类指令的结构化结果，随骰娘回复写进跑团日志
        {
            dice::ProcessingScope builtinScope(dice::ProcessingSource{"内置指令", msg.content.substr(0, msg.content.find_first_of(" \t")), "", ""});
            reply = cmdRouter.handleMessage(replyContext);
            // 紧跟 handleMessage 取走：后面的插件钩子也可能执行指令，会覆盖它。
            commandInfo = cmdRouter.takeCommandInfo();
            if (reply.empty()) commandInfo = nullptr;
        }
        auto replySources = cmdRouter.lastProcessingSources();
        bool processingPartial = cmdRouter.lastProcessingPartial() || receivedHook.failed || receivedHook.pending;
        if (!reply.empty() && replySources.empty())
            replySources = {{cmdRouter.lastReplyCategory() == "plugin" ? "规则包指令" : "内置指令", msg.content.substr(0, msg.content.find_first_of(" \t")), "", ""}};
        const auto officialCard = cmdRouter.lastOfficialCard();
        const bool snAcknowledgment = cmdRouter.lastReplyIsSnAcknowledgment();
        dice::ContentFormat replyFormat = dice::I18n::endOutboundCapture();
        bool didCommand = !reply.empty();
        dice::JsPluginManager::Result commandHook;
        if (didCommand && !cmdRouter.lastShortcutWasPlugin() && jsMod.ready() && (!cmdRouter.isGroupDisabled(msg) || forcedByAt))
            if (auto body = cmdRouter.commandBody(msg.content); body && !body->empty())
                // 规则包自带的指令词不在内置指令表里，不能照内置指令拆。
                commandHook = jsMod.handleCommandReceived(msg, cmdRouter.lastReplyCategory() == "plugin"
                    ? *body : dice::plugin_command_priority::separatedCoreCommand(*body), cmdRouter.jsPrivilegeLevel(msg));

        // 阶段3：回复来源分类（builtin/plugin/reply），供 AI 翻译按范围过滤。
        std::string replySrc = cmdRouter.lastShortcutWasPlugin() ? "plugin_command" : "builtin";
        // No command matched → custom replies, unless the group is disabled or has
        // custom replies turned off (.group +禁用回复).
        bool replyOff = msg.type == dice::MessageType::kGroup && !msg.targetId.empty()
                        && cmdRouter.isReplyDisabledFor(msg.platform, msg.targetId, msg.adapterId);
        // 自控：操作者用骰娘账号手打的消息走**完整管线**（内置/插件/自定义回复）；
        // 骰娘自己的回复回声已在适配器层被自回声去重丢弃，不会到这里，故无需在此限制。
        if (reply.empty() && (!disabled || forcedByAt)) {
            reply = replyFallback(msg, replySrc, &replySources, &processingPartial);
            replyFormat = dice::ContentFormat::kPlainText;
        }
        // 原版 WhisperIgnored 事件：没有任何功能接手的私聊消息。
        if (reply.empty() && !didCommand && msg.type == dice::MessageType::kPrivate && !msg.fromSelf
            && !cmdRouter.isBlocked(msg)) {
            nlohmann::json event = nlohmann::json::object();
            if (cmdRouter.legacyEvent("WhisperIgnored", msg, event) && event.contains("msg_reply") && event["msg_reply"].is_string()) {
                reply = event["msg_reply"].get<std::string>(); replySrc = "plugin";
                replyFormat = dice::ContentFormat::kPlainText;
            }
        }
        // Resolve each source before joining. A plugin hook belongs to the actor even
        // when the adjacent built-in command rolls for somebody else's character.
        if (!reply.empty())
            reply = cmdRouter.finalizeReply(msg, didCommand ? replyContext.subject() : msg, std::move(reply), replyFormat);
        // onMessageReceived is observational: it must not suppress a built-in or
        // extension command. Preserve both replies in SealDice hook-before-command order.
        if (!receivedHook.reply.empty()) {
            receivedHook.reply = cmdRouter.finalizeReply(msg, msg, std::move(receivedHook.reply), dice::ContentFormat::kPlainText);
            for (const auto& source : receivedHook.sources) dice::addProcessingSource(replySources, source);
            if (reply.empty()) {
                reply = receivedHook.reply; replySrc = "plugin";
                replyFormat = dice::ContentFormat::kPlainText;
            } else {
                auto joined = dice::joinReplyContent({{receivedHook.reply, dice::ContentFormat::kPlainText}, {reply, replyFormat}});
                reply = std::move(joined.text); replyFormat = joined.format;
            }
        }
        if (!commandHook.reply.empty()) {
            commandHook.reply = cmdRouter.finalizeReply(msg, msg, std::move(commandHook.reply), dice::ContentFormat::kPlainText);
            for (const auto& source : commandHook.sources) dice::addProcessingSource(replySources, source);
            if (reply.empty()) {
                reply = commandHook.reply; replySrc = "plugin";
                replyFormat = dice::ContentFormat::kPlainText;
            } else {
                auto joined = dice::joinReplyContent({{reply, replyFormat}, {commandHook.reply, dice::ContentFormat::kPlainText}});
                reply = std::move(joined.text); replyFormat = joined.format;
            }
        }
        processingPartial = processingPartial || commandHook.failed || commandHook.pending;
        if (replySrc == "plugin_command") didCommand = true;
        // ── 先在消息线程消费本条消息的一次性路由状态 ─────────────
        // 回复投递可能转入 AI 后台线程，这些状态晚取会被下一条消息拿走/污染。
        std::string aiCat = (replySrc == "plugin" || replySrc == "plugin_command") ? "plugin"
                          : (replySrc == "reply")  ? "custom"
                          : cmdRouter.lastReplyCategory();
        std::string quoteId = cmdRouter.takeQuoteOverride();
        std::vector<std::string> fwdNodes = cmdRouter.takeForwardNodes();

        // 本群被链接时，将入站消息带来源前缀转发。
        // 即时转发到目标窗口；骰娘回复（对齐 logEcho）在 finishReply 定稿后再转发。
        // .link 指令本身不转发（防环）。
        bool linkReplyOk = false;
        if (msg.type == dice::MessageType::kGroup && !msg.targetId.empty() && !msg.fromSelf) {
            auto aims = cmdRouter.linkAimsFor(msg.platform, msg.targetId);
            if (!aims.empty()) {
                std::string body = msg.content;
                size_t st = body.find_first_not_of(" \t");
                bool isLinkCmd = false;
                if (st != std::string::npos) {
                    std::string t = body.substr(st);
                    if (!t.empty() && (t[0] == '.' || t[0] == '!' || t[0] == '/' || (unsigned char)t[0] >= 0xE0)) {   // 前缀 . ! / 。 ！
                        size_t k = ((unsigned char)t[0] >= 0xE0) ? 3 : 1;   // CJK 前缀 3 字节
                        if (t.size() > k && t.compare(k, 4, "link") == 0) isLinkCmd = true;
                    }
                }
                if (!isLinkCmd) {
                    linkReplyOk = true;
                    std::string who = (msg.senderName.empty() ? msg.senderId : msg.senderName) + "(" + msg.senderId + ")";
                    std::string base = msg.rawContent.empty() ? msg.content : msg.rawContent;
                    for (auto& aim : aims)
                        cmdRouter.linkForward(msg, aim, "[" + who + "] " + base);
                }
            }
        }

        // ── 统一的回复投递（润色→翻译→link转发→日志→发送）────────
        // AI 网关是同步 curl（最长 30s），此前润色/翻译/对话都直接跑在适配器消息线程
        // 上，一次超时全部指令失效 30 秒。需要 AI 后处理的回复把这一整段投给
        // aiwork::Worker 后台执行；不需要 AI 时原地执行，行为与旧版完全一致。
        auto finishReply = [&adapterMgr, &cmdRouter, &configMgr, &db, &jsMod, officialCard, snAcknowledgment, commandInfo,
                            forcePlainText, preferredReplyFormat, replyStyle, replySources, processingPartial,
                            replyPrepared = !reply.empty(), processingTrigger = dice::activeProcessingContext.trigger](
            const dice::Message& msg, std::string reply, std::string broadcast,
            const std::string& aiCat, const std::string& quoteId,
            std::vector<std::string> fwdNodes, bool linkReplyOk,
            dice::ContentFormat replyFormat, bool wholeRoom = false) {
            dice::ProcessingContext processing{replySources, processingTrigger,
                processingPartial ? "已生成回复；处理链存在失败或尚未完成的异步任务，具体结果见相邻记录"
                                  : "处理完成，生成 1 条回复", dice::notice::messageOrigin(msg, adapterMgr)};
            if (processing.sources.empty()) processing.sources = {{"AI 对话", "", "", ""}};
            dice::ProcessingScope processingScope(processing);
            const auto target = (msg.type == dice::MessageType::kPrivate ? "私聊 " : "群 ") + msg.targetId;
            const auto replyPlan = reply.empty() ? nullptr : std::make_shared<dice::PreparedOutput>(target, reply, processing);
            if (replyPlan && !dice::ai::traceContext().empty())
                DICE_LOG_INFO_M("AI 对话", "{} 回复进入发送流程，发送关联 msgID:{}", dice::ai::traceContext(), replyPlan->id);
            const bool officialCardMatched = officialCard && reply == officialCard->original;
            std::vector<dice::presentation::Action> replyActions;
            // AI replies can arrive later, on a different thread. Never fill missing
            // attributes of a delegated command from the sender's card a second time.
            if (!replyPrepared && !reply.empty())
                reply = cmdRouter.finalizeReply(msg, msg, std::move(reply), replyFormat);
            if (!broadcast.empty())
                broadcast = cmdRouter.finalizeReply(msg, msg, std::move(broadcast), dice::ContentFormat::kPlainText);
            // Resolve semantic presentation components after all ordinary
            // template variables, but before AI and logging. The same advanced
            // reply therefore renders appropriately on every adapter.
            if (!reply.empty()) {
                auto expanded = dice::presentation::expandComponents(
                    reply, replyStyle, preferredReplyFormat, msg.platform == "qq_official");
                reply = std::move(expanded.text);
                replyActions = std::move(expanded.actions);
                if (expanded.usedMarkdown) replyFormat = dice::ContentFormat::kMarkdown;
            }
            if (!broadcast.empty())
                broadcast = dice::presentation::expandComponents(
                    broadcast, replyStyle, dice::ContentFormat::kPlainText).text;
            // 阶段2：AI 润色 —— 类别在覆盖范围内 + 总开关+润色开关开启。失败/超时/
            // 破坏数字一律回退原文，绝不影响掷骰结果。
            if (!reply.empty() && !msg.fromSelf
                && dice::aipolish::enabled(configMgr) && dice::aipolish::covers(configMgr, aiCat)) {
                reply = dice::aipolish::polish(configMgr, msg.content, reply, replyFormat);
            }
            // 阶段3：AI 翻译 —— 本群/本用户 .lang 切到骰主自定义语言时，回复先按正常
            // 语言生成，发送前大模型翻译成目标语言（带缓存）。按覆盖范围过滤。
            if (!reply.empty() && !msg.fromSelf && dice::aitrans::enabled(configMgr)) {
                std::string tgt = cmdRouter.aiLangFor(msg);
                if (!tgt.empty() && dice::aitrans::covers(configMgr, aiCat))
                    reply = dice::aitrans::translate(configMgr, tgt, reply, replyFormat);
            }
            // AI may translate the human-facing action labels. Visual replies
            // retain the command hint syntax. Update labels only: rediscovering
            // commands would discard custom prefixes or parse arguments as help.
            if (!reply.empty() && replyStyle == dice::PresentationStyle::kVisual) {
                dice::presentation::refreshActionLabels(reply, replyActions);
            }
            if (reply.empty() && broadcast.empty()) return;
            // 官方 QQ 不能改群名片。.sn 的内容改放到回复第一行；转发与聊天窗看到的是同一段文字。
            const std::string snBanner = reply.empty() || snAcknowledgment ? std::string() : cmdRouter.officialSnBanner(msg);
            const std::string visibleReply = snBanner.empty() ? reply : snBanner + "\n" + reply;
            // .link：骰娘回复按最终文本转发到链接目标。
            if (linkReplyOk && !reply.empty()
                && msg.type == dice::MessageType::kGroup && !msg.targetId.empty() && !msg.fromSelf) {
                for (auto& aim : cmdRouter.linkAimsFor(msg.platform, msg.targetId))
                    cmdRouter.linkForward(msg, aim, visibleReply);
            }
            // .log 游戏日志：记录骰娘回复正文（入站已在消息线程记过）。官方 QQ 的 .sn
            // 状态行只是名片的替代展示，每条回复都会重复一遍，写进跑团日志会让记录一片混乱。
            // commandInfo 属于触发这次处理的指令；AI 对话等整群回复不带。
            if (!reply.empty()) cmdRouter.recordBotReply(msg, reply, wholeRoom ? nlohmann::json() : commandInfo);
            // 模拟聊天窗 + chat.db 持久化（骰娘侧）。私聊使用稳定的
            // private:<用户号> 作用域，避免不同私聊混在旧的空 groupId 中。
            // 会自己记录出站消息的适配器（OneBot）等平台确认后逐条记，这里不再写一份。
            const auto replyAdapter = adapterMgr.getAdapter(msg.adapterId);
            const bool adapterRecords = replyAdapter && replyAdapter->recordsOutgoing();
            if (!adapterRecords && ((msg.type == dice::MessageType::kGroup && !msg.targetId.empty())
                || (msg.type == dice::MessageType::kPrivate && !msg.senderId.empty()))) {
                std::string chatScope = msg.type == dice::MessageType::kPrivate
                    ? "private:" + msg.senderId : msg.targetId;
                std::string key = msg.platform + ":" + chatScope;
                // 骰娘自己的消息也显示名字（QQ 昵称，缺失回退「骰娘」）。
                std::string botName;
                if (auto ba = adapterMgr.getAdapter(msg.adapterId)) botName = ba->getLoginName();
                if (botName.empty()) botName = "\xe9\xaa\xb0\xe5\xa8\x98";   // 骰娘
                if (!reply.empty()) dice::GroupChatLog::instance().add(key, botName, msg.selfId, visibleReply, true, {}, msg.adapterId);
                if (!broadcast.empty()) dice::GroupChatLog::instance().add(key, "\xF0\x9F\x93\xA2", msg.selfId, broadcast, true, {}, msg.adapterId);
                if (!reply.empty() && dice::chat_persistence::enabledFor(
                        configMgr, cmdRouter, msg.platform, msg.adapterId, chatScope)) {
                    if (auto* cst = db.getChatStorage()) {
                        try {
                            dice::ChatMsgRow rout;
                            rout.platform = msg.platform; rout.adapterId = msg.adapterId; rout.groupId = chatScope;
                            rout.userId = msg.selfId; rout.sender = botName;
                            rout.content = visibleReply; rout.self = 1;
                            rout.time = static_cast<int64_t>(std::time(nullptr));
                            cst->insert(rout);
                        } catch (...) { DICE_LOG_EXCEPTION("outgoing chat message database write"); }
                    }
                }
            }
            // SealDice onMessageSend observes the final text after it has been
            // delivered. Hook-originated direct sends intentionally do not
            // recurse into this path, preventing an accidental message loop.
            auto notifySent = [&](const auto& adapter, const std::string& text, bool privateOut) {
                if (!jsMod.ready() || text.empty()) return;
                dice::OutboundScope newHookOutput(nullptr);
                dice::Message sent;
                sent.platform = adapter->platform(); sent.adapterId = adapter->id();
                sent.selfId = adapter->getLoginId(); sent.senderId = adapter->getLoginId();
                sent.senderName = adapter->getLoginName(); sent.targetId = msg.targetId;
                sent.extra = msg.extra;
                if (sent.extra.is_object()) sent.extra.erase("__identity_native_sender");
                sent.type = privateOut ? dice::MessageType::kPrivate : msg.type;
                sent.content = text; sent.rawContent = text; sent.displayContent = text;
                sent.timestamp = static_cast<int64_t>(std::time(nullptr)); sent.fromSelf = true;
                if (!cmdRouter.isGroupDisabled(msg) || (cmdRouter.listenAtWhenOff(msg) && dice::CommandRouter::isAtSelf(msg)))
                    jsMod.handleMessageSend(msg, sent);
            };

            if (!reply.empty()) {
                // Actual outgoing content is logged by the transport after all
                // platform formatting; logging here used to claim a send before it happened.
                // A handler may ask to quote a DIFFERENT message (e.g. .log on quotes
                // the previous .log off). Override the quoted id on a copy of msg.
                dice::Message replyMsg = msg;
                replyMsg.snBanner = snBanner;
                if (!snBanner.empty()) {
                    replyMsg.snBannerStyle = cmdRouter.officialSnBannerStyle(msg);
                    replyMsg.snBannerTemplate = cmdRouter.officialSnBannerTemplate(msg);
                    replyMsg.snBannerColor = cmdRouter.officialSnBannerColor(msg);
                }
                replyMsg.forcePlainText = forcePlainText;
                replyMsg.textPreferenceCaptured = true;
                if (!forcePlainText) replyMsg.presentationActions = replyActions;
                // Only the unchanged built-in reply may use its structured snapshot.
                // AI/plugin replacement, forwarding and other adapters keep normal text.
                replyMsg.qqRichReply.reset();
                if (!forcePlainText && msg.platform == "qq_official" && officialCardMatched
                    && replyFormat == dice::ContentFormat::kPlainText) {
                    auto renderedCard = std::make_shared<dice::qq_rich::Card>(*officialCard);
                    renderedCard->original = reply;
                    replyMsg.qqRichReply = std::move(renderedCard);
                }
                if (!quoteId.empty()) replyMsg.id = quoteId;
                // 分段发送：超长回复切成多段；首段引用回复，其余作为普通消息（避免 N 次引用）。
                // 引用开关：骰主关「引用投掷对象发言」后，首段也不引用（但 .log on 等指定引用
                // 的 quoteOverride 仍生效——那是刻意的定向引用）。
                bool quote = !wholeRoom && (cmdRouter.quoteReplyEnabled() || !quoteId.empty());
                if (msg.platform == "qq_official") {
                    // A quote reference is not a passive-reply msg_id. New QQ
                    // events provide msg_idx; retain the current message ID for
                    // reply authorization even when quoting another message.
                    replyMsg.id = msg.id;
                }
                auto segs = cmdRouter.segmentReply(reply, msg.platform);
                bool priv = msg.type == dice::MessageType::kPrivate;
                // #6 合并转发(聊天记录)：仅群消息、开关开启、且**回复字符数超过阈值**(默认1200，
                // 应用于所有回复内容)时强制转发。节点也遵守分段设置：有显式节点(.coc/.dnd 每条
                // 结果)就逐个再按分段切，否则整段按分段切。适配器不支持则回退普通分段发送。
                bool wantForward = !forcePlainText && !priv && !msg.targetId.empty() && cmdRouter.forwardEnabled()
                    && dice::CommandRouter::textCharCount(reply) > cmdRouter.forwardThreshold();
                if (wantForward) {
                    if (!fwdNodes.empty()) {
                        std::vector<std::string> nodes;
                        for (auto& n : fwdNodes)
                            for (auto& s : cmdRouter.segmentReply(n, msg.platform)) nodes.push_back(s);
                        fwdNodes = std::move(nodes);
                    } else {
                        fwdNodes = segs;   // segs 已是 segmentReply(reply)，天然遵守分段设置
                    }
                }
                // 多段时不混用「引用回复 + 普通消息」：QQ 客户端会把引用消息排到普通消息之后，
                // 造成分段 A/B 倒序显示（.draw 长结果尤其明显）。只有单段才引用；多段全部按
                // 普通消息「顺序」发，保证 A→B 阅读顺序一致。
                bool quoteFirst = quote && segs.size() == 1;
                // A historical logical message ID is not a QQ reference index.
                // Without that message's index, send the reply without a quote.
                if (quoteFirst && msg.platform == "qq_official" && (quoteId.empty() || quoteId == msg.id))
                    replyMsg.extra["__qq_quote_reference"] = quoteId.empty() ? msg.id : quoteId;
                auto sendSegs = [&](const auto& a) {
                    dice::OutboundScope outputScope(replyPlan);
                    if (wantForward && !fwdNodes.empty()) {
                        auto nodes = fwdNodes;
                        if (!replyMsg.snBanner.empty() && !nodes.front().empty())
                            nodes.front() = replyMsg.snBanner + "\n" + nodes.front();
                        if (a->sendGroupForwardMsgFormatted(msg.targetId, nodes, replyFormat)) {
                            notifySent(a, visibleReply, false);
                            return;
                        }
                    }
                    for (size_t k = 0; k < segs.size(); ++k) {
                        dice::OutboundScope partScope(replyPlan, k + 1, segs.size());
                        // 分段之间留几毫秒，避免同一适配器并发发消息导致客户端乱序。
                        if (k > 0) std::this_thread::sleep_for(std::chrono::milliseconds(30));
                        if (forcePlainText || a->platform() == "qq_official"
                            || a->platform() == "kook" || a->platform() == "discord") {
                            auto part = replyMsg;
                            if (k > 0) {
                                part.presentationActions.clear();
                                part.qqRichReply.reset();
                                part.snBanner.clear();
                            }
                            if (!(k == 0 && quoteFirst) && a->platform() != "qq_official") part.id.clear();
                            a->sendReplyFormatted(part, segs[k], replyFormat);
                        }
                        else if (k == 0 && quoteFirst) a->sendReplyFormatted(replyMsg, segs[0], replyFormat);
                        // 私聊回复发到 targetId（普通私聊=对方=senderId；自身消息自控时
                        // =对话对方，避免回复发给骰娘自己）。sendReply 亦用 targetId，一致。
                        else if (priv) a->sendPrivateMessageFormatted(msg.targetId, segs[k], replyFormat);
                        else a->sendGroupMessageFormatted(msg.targetId, segs[k], replyFormat);
                        const std::string sent = (k == 0 && !replyMsg.snBanner.empty())
                            ? replyMsg.snBanner + "\n" + segs[k] : segs[k];
                        notifySent(a, sent, priv);
                    }
                };
                // 只通过消息来源的那个适配器回复，避免多账号/多适配器时串台。
                bool foundSender = false;
                if (auto a = adapterMgr.getAdapter(msg.adapterId)) {
                    if (a->isConnected()) { foundSender = true; sendSegs(a); }
                } else {
                    for (auto& ad : adapterMgr.allAdapters())   // 回退：来源不明时发首个已连接
                        if (ad->isConnected()) { foundSender = true; sendSegs(ad); break; }
                }
                if (!foundSender && replyPlan)
                    dice::OutboundAttempt{{replyPlan}, msg.adapterId, target, reply}.failed("没有可用的来源适配器，没有提交发送");
            }
            // Send the broadcast as its own plain message to the triggering group,
            // via the originating adapter (after the command reply).
            if (!broadcast.empty()) {
                const auto plan = std::make_shared<dice::PreparedOutput>("群 " + msg.targetId, broadcast,
                    dice::ProcessingContext{{{"广播", "触发式公告", "", ""}}, processingTrigger, "生成独立公告"});
                dice::OutboundScope broadcastScope(plan);
                if (auto a = adapterMgr.getAdapter(msg.adapterId)) {
                    a->sendGroupMessage(msg.targetId, "\xF0\x9F\x93\xA2 " + broadcast);  // 📢
                    notifySent(a, "\xF0\x9F\x93\xA2 " + broadcast, false);
                }
            }
        };

        // 智能化阶段A：AI 对话回复 —— 前面都没回复时，被 @骰娘 / 命中关键词 / 概率待机
        // 触发 → 用「人设 + chat.db 近期上下文」生成一条对话回复。强限频防刷屏；仅群聊。
        // 阶段E：若命中某 NPC（名字/触发词），优先以该 NPC 身份回复（人设/模型覆盖）。
        // 触发判定留在消息线程（廉价），上下文/记忆检索/图像识别/生成/工具调用整段
        // 投给 AI 后台线程 —— 大模型再慢也不影响其他指令；完成后经 finishReply 发送。
        uint64_t observation = 0;
        if (reply.empty() && !disabled && !replyOff && !msg.fromSelf && msg.type == dice::MessageType::kGroup
            && !cmdRouter.lastShortcutHandled()) {
            observation = turns.observe(msg, [&] {
                if (cmdRouter.commandBody(msg.content)) return std::string();
                return dice::aichat::truncateChars(dice::aichat::cleanForAi(configMgr, msg.content), 240);
            });
        }
        if (reply.empty() && !cmdRouter.lastShortcutHandled() && !disabled && !replyOff && !msg.fromSelf
            && msg.type == dice::MessageType::kGroup && !msg.targetId.empty() && !dice::aichat::mentionsOnlyOthers(msg)
            && (dice::aichat::enabled(configMgr) || dice::ainpc::enabled(configMgr))
            && cmdRouter.aiEnabledForGroup(msg.platform, msg.targetId, msg.adapterId)      // 本账号在本群的 AI 开关
            && cmdRouter.aiWhitelistOk(msg.platform, msg.targetId, true)) { // AI 白名单模式
            bool atMe = !msg.selfId.empty()
                && std::find(msg.atList.begin(), msg.atList.end(), msg.selfId) != msg.atList.end();
            std::string trigText = msg.displayContent.empty() ? msg.content : msg.displayContent;
            std::string gkey = msg.platform + ":" + msg.targetId;
            dice::ainpc::Npc npc;
            bool npcHit = dice::ainpc::enabled(configMgr)
                && dice::ainpc::match(configMgr, gkey, dice::aichat::cleanForAi(configMgr, trigText), npc);
            dice::aichat::Trigger tkind = dice::aichat::enabled(configMgr)
                ? dice::aichat::triggerKind(configMgr, trigText, atMe) : dice::aichat::Trigger::None;
            using Turns = dice::aichat::ConversationTurns;
            using Action = dice::aichat::TurnAction;
            Turns::Key room{msg.platform, msg.adapterId, msg.targetId, ""};
            const auto cooldownKey = nlohmann::json(room).dump();
            bool continuation = false;
            if (!npcHit && tkind != dice::aichat::Trigger::Strong) {
                if (auto role = turns.currentRole(room)) {
                    if (role->empty()) continuation = dice::aichat::enabled(configMgr);
                    else if (dice::ainpc::enabled(configMgr)) {
                        for (auto& active : dice::ainpc::list(configMgr, gkey)) {
                            if (*role != (active.id.empty() ? active.name : active.id)) continue;
                            npc = active; npcHit = true; continuation = true;
                            break;
                        }
                    }
                }
            }
            if (npcHit) room[3] = npc.id.empty() ? npc.name : npc.id;
            bool defaultHit = !npcHit && tkind != dice::aichat::Trigger::None;
            // 语音消息：文字触发判断在转写之后进行（后台线程），这里只认出「带语音」。
            bool voiceCand = !continuation && !npcHit && !defaultHit && dice::aispeech::hasVoice(msg) && dice::aispeech::enabled(configMgr);
            // 被@、命中关键词或 NPC 时可以跳过冷却，是否接话仍由本轮决策判断。
            bool bypassCd = npcHit || tkind == dice::aichat::Trigger::Strong;
            bool cdOk = continuation || voiceCand || bypassCd;
            if (!cdOk && defaultHit) {
                cdOk = dice::aichat::cooldownOk(configMgr, cooldownKey);   // 消费式：只调用一次
                if (!cdOk) DICE_LOG_DEBUG_M("AI 对话", "群 {} 待机搭话冷却中，不回复。", msg.targetId);
            }
            if ((continuation || npcHit || defaultHit || voiceCand) && cdOk) {
                std::string senderNick = msg.senderName.empty() ? msg.senderId : msg.senderName;
                dice::aitools::ToolExec toolExec = dice::aitools::enabled(configMgr) ? makeAiTool(msg) : nullptr;
                bool lnk = linkReplyOk;
                dice::Message msgC = msg;
                // Snapshot the high-water mark before this incoming message is persisted.
                const int rounds = dice::aichat::contextRounds(configMgr);
                int64_t historyEnd = 0;
                if (rounds > 0) {
                    if (auto* cst = db.getChatStorage()) {
                        try {
                            auto latest = cst->max(&dice::ChatMsgRow::id);
                            if (latest) historyEnd = *latest;
                        } catch (...) { DICE_LOG_EXCEPTION("AI chat history boundary"); }
                    }
                }
                auto job = [&turns, room, &configMgr, &cmdRouter, &db, &adapterMgr, finishReply, msgC, gkey, npc, npcHit,
                            senderNick, trigText, toolExec, lnk, tkind, voiceCand, kbSearch, rounds, historyEnd, continuation, cooldownKey, voiceReady = false,
                            extraLines = dice::aichat::History{}, anchorImage = std::optional<std::string>{}](const std::vector<dice::Message>& batch,
                            bool canWait, const std::function<bool()>& newer) mutable -> Action {
                    auto allowed = [&] {
                        return !cmdRouter.isGroupDisabled(msgC) && !cmdRouter.isGroupLocked(msgC) && !cmdRouter.isBlocked(msgC)
                            && !cmdRouter.isReplyDisabledFor(msgC.platform, msgC.targetId, msgC.adapterId)
                            && cmdRouter.aiEnabledForGroup(msgC.platform, msgC.targetId, msgC.adapterId)
                            && cmdRouter.aiWhitelistOk(msgC.platform, msgC.targetId, true)
                            && (npcHit ? dice::ainpc::enabled(configMgr) : dice::aichat::enabled(configMgr) || (voiceCand && dice::ainpc::enabled(configMgr)));
                    };
                    if (!allowed()) return Action::DropFirst;
                    dice::ai::TraceScope trace("[" + msgC.platform + " 群 " + msgC.targetId + " 消息 " + msgC.id + "]");
                    DICE_LOG_INFO_M("AI 对话", "{} {}，合并 {} 条发言。", dice::ai::traceContext(),
                        continuation ? "接续对话" : npcHit ? "NPC 触发" : "对话触发", batch.size());
                    // 语音：先转文字，再用转写结果做触发判断（语音里无法 @，只看 NPC/关键词/待机）。
                    std::string voiceText;
                    if (!voiceReady && dice::aispeech::hasVoice(msgC) && dice::aispeech::enabled(configMgr)) {
                        auto adapter = adapterMgr.getAdapter(msgC.adapterId);
                        voiceText = dice::aispeech::transcribe(configMgr, adapter.get(), msgC);
                        if (!voiceText.empty()) DICE_LOG_INFO_M("AI 语音", "{} 转写结果：{}", dice::ai::traceContext(), voiceText);
                        if (!voiceText.empty()) trigText = trigText.empty() ? voiceText : (trigText + " " + voiceText);
                    }
                    if (voiceCand && !voiceReady) {
                        if (voiceText.empty()) return Action::DropFirst;
                        std::string clean = dice::aichat::cleanForAi(configMgr, trigText);
                        npcHit = dice::ainpc::enabled(configMgr) && dice::ainpc::match(configMgr, gkey, clean, npc);
                        if (npcHit) turns.resolvedRole(room, npc.id.empty() ? npc.name : npc.id);
                        tkind = npcHit || !dice::aichat::enabled(configMgr) ? dice::aichat::Trigger::None
                              : dice::aichat::triggerKind(configMgr, trigText, false);
                        if (!npcHit && tkind == dice::aichat::Trigger::None) return Action::DropFirst;
                        if (!npcHit && tkind == dice::aichat::Trigger::Standby && !dice::aichat::cooldownOk(configMgr, cooldownKey)) {
                            DICE_LOG_DEBUG_M("AI 对话", "群 {} 待机搭话冷却中，不回复。", msgC.targetId);
                            return Action::Skip;
                        }
                    }
                    voiceReady = true;
                    const std::string curText = dice::aichat::cleanForAi(configMgr, trigText);
                    const std::string quotedId = msgC.extra.is_object()
                        ? msgC.extra.value("quoted_message_id", std::string()) : std::string();
                    const bool vision = dice::aivision::enabled(configMgr);
                    auto ctx = dice::aichat::loadTurnHistory(configMgr, db.getChatStorage(), msgC,
                        rounds, historyEnd, quotedId, vision, curText);
                    // 多模态 —— 消息带图且开启图像识别时，识别图片内容并注入当前消息。
                    if (!anchorImage && vision && !msgC.rawContent.empty()) {
                        bool recognized = false;
                        anchorImage = dice::aivision::describe(configMgr, msgC.rawContent, dice::aichat::truncateChars(curText, 300), &recognized);
                        if (recognized && rounds > 0)
                            dice::aichat::recentImages().remember({msgC.platform, msgC.adapterId, msgC.targetId, msgC.id}, *anchorImage);
                    }
                    const auto image = anchorImage.value_or(std::string());
                    bool addressed = (!continuation && npcHit) || dice::CommandRouter::isAtSelf(msgC)
                        || std::any_of(ctx.begin(), ctx.end(), [](const auto& line) { return line.quoted && line.self; });
                    for (size_t i = 1; i < batch.size(); ++i) {
                        const auto& m = batch[i];
                        if (cmdRouter.isBlocked(m)) {
                            if (i > extraLines.size()) extraLines.push_back({});
                            continue;
                        }
                        if (m.senderId != msgC.senderId) toolExec = nullptr;
                        if (dice::CommandRouter::isAtSelf(m)) addressed = true;

                        if (npcHit && !addressed) {
                            dice::ainpc::Npc named;
                            addressed = dice::ainpc::match(configMgr, gkey, m.content, named) && named.name == npc.name;
                        }
                        if (i <= extraLines.size()) continue;
                        auto words = dice::aichat::cleanForAi(configMgr, m.displayContent.empty() ? m.content : m.displayContent);
                        if (dice::aispeech::enabled(configMgr) && dice::aispeech::hasVoice(m)) {
                            auto adapter = adapterMgr.getAdapter(m.adapterId);
                            words += " " + dice::aispeech::transcribe(configMgr, adapter.get(), m);
                        }
                        std::string observation;
                        if (vision && !m.rawContent.empty()) {
                            bool recognized = false;
                            observation = dice::aivision::describe(configMgr, m.rawContent, dice::aichat::truncateChars(words, 300), &recognized);
                            if (recognized && rounds > 0)
                                dice::aichat::recentImages().remember({m.platform, m.adapterId, m.targetId, m.id}, observation);
                        }
                        extraLines.push_back({m.senderName.empty() ? m.senderId : m.senderName, words, false, false,
                            dice::aichat::truncateChars(observation, 480), true});
                    }
                    std::vector<size_t> visible{0};
                    dice::aichat::TurnFocus focus;
                    dice::aichat::History batchLines{{senderNick, curText, false, false, image}};
                    batchLines.insert(batchLines.end(), extraLines.begin(), extraLines.end());
                    auto label = [&](size_t index, size_t ordinal) {
                        const auto& m = batch[index];
                        auto& line = batchLines[index];
                        line.ref = "m" + std::to_string(ordinal);
                        line.messageId = m.id;
                        line.speakerId = m.senderId;
                        line.atBot = dice::CommandRouter::isAtSelf(m);
                        const auto quote = m.extra.find("quoted_message_id");
                        if (quote == m.extra.end() || !quote->is_string()) return;
                        const auto& id = quote->get_ref<const std::string&>();
                        if (id.empty()) return;
                        if (index && id == msgC.id) line.replyTo = "m1";
                        else for (const auto& h : ctx)
                            if (h.messageId == id) { line.replyTo = h.ref; break; }
                    };
                    label(0, 1);
                    for (size_t i = 0; i < extraLines.size(); ++i) {
                        const auto& line = extraLines[i];
                        if (!line.supplement || cmdRouter.isBlocked(batch[i + 1])) continue;
                        visible.push_back(i + 1);
                        if (!dice::CommandRouter::isAtSelf(msgC) && dice::CommandRouter::isAtSelf(batch[i + 1]))
                            focus.target = visible.size();
                        label(i + 1, visible.size());
                        ctx.push_back(batchLines[i + 1]);
                    }
                    auto adapter = adapterMgr.getAdapter(msgC.adapterId);
                    const bool likes = adapter && adapter->supportsMessageLike() &&
                        dice::aichat::conf(configMgr).value("reaction_enabled", false);
                    auto observationsAfter = [&](size_t index) {
                        auto updates = turns.updates(room, batch.size(), index);
                        std::erase_if(updates, [&](const auto& u) {
                            auto sender = msgC;
                            sender.senderId = u.senderId;
                            return cmdRouter.isBlocked(sender);
                        });
                        return updates;
                    };
                    {
                        const auto plan = dice::aichat::planTurn(configMgr, ctx, senderNick, curText, image,
                            npcHit ? npc.name : std::string(), canWait, addressed, npcHit ? npc.modelId : std::string(),
                            &focus, npc.persona, likes, &batchLines.front(), observationsAfter(0));
                        if (newer()) return Action::Recheck;
                        if (plan != Action::Reply) return plan;
                    }
                    const bool roomReply = focus.target == 0;
                    const auto selected = roomReply ? 0 : visible.at(focus.target - 1);
                    const auto& recipient = batch[selected];
                    const auto& subject = batchLines[selected];
                    if (selected != 0) {
                        const auto quote = recipient.extra.is_object()
                            ? recipient.extra.value("quoted_message_id", std::string()) : std::string();
                        ctx = dice::aichat::loadTurnHistory(configMgr, db.getChatStorage(), recipient,
                            rounds, historyEnd, quote, vision, subject.text);
                        dice::aichat::appendBatchContext(ctx, batchLines, visible, selected, batch, quote);
                    }
                    dice::aichat::retainThread(ctx, focus);
                    auto turnQuery = subject.text;
                    if (roomReply) {
                        for (const auto& line : ctx) if (line.supplement)
                            turnQuery += "\n" + dice::aichat::truncateChars(line.sender, 48) + "：" + dice::aichat::truncateChars(line.text, 200);
                    }
                    const auto audience = roomReply ? std::string("全群") : "第" + std::to_string(focus.target) + "条发言（" +
                        (recipient.senderName.empty() ? recipient.senderId : recipient.senderName) + "）";
                    if (!allowed() || cmdRouter.isBlocked(recipient)) return Action::Skip;
                    DICE_LOG_DEBUG_M("AI 对话", "群 {} 开始生成回复：{}{}。", msgC.targetId,
                                     npcHit ? "NPC「" + npc.name + "」" : std::string("骰娘"),
                                     tkind == dice::aichat::Trigger::Standby ? "（待机搭话）" : "");
                    const auto maySend = [&](const std::string& draft) {
                        if (!allowed() || cmdRouter.isBlocked(recipient)) return false;
                        auto updates = observationsAfter(selected);
                        if (!updates.empty() && dice::aichat::draftSuperseded(configMgr, npcHit, recipient,
                                dice::aichat::conversationTurn(ctx, subject.sender, subject.text, subject.image, &subject),
                                draft, updates, npc.modelId)) {
                            DICE_LOG_INFO_M("AI 对话", "{} 随后的群聊已解决或更正原问题，收起拟回复。", dice::ai::traceContext());
                            return false;
                        }
                        return allowed() && !cmdRouter.isBlocked(recipient);
                    };
                    if (likes && focus.like && !roomReply) {
                        if (recipient.id.empty() || !maySend("给原消息点赞") ||
                            !dice::aichat::conf(configMgr).value("reaction_enabled", false) ||
                            !adapter->likeMessage(recipient)) return Action::Skip;
                        DICE_LOG_INFO_M("AI 对话", "{} 已提交对消息 {} 的点赞。", dice::ai::traceContext(), recipient.id);
                        return Action::Reply;
                    }
                    // 阶段B：注入本群滚动摘要（快速读）；阶段C：按当前消息向量检索相关持久事实
                    //（embedding 同样是网络调用，必须在后台线程）。
                    std::string memBg;
                    if (dice::aimemory::shortEnabled(configMgr))
                        memBg = dice::aimemory::currentSummary(db.getChatStorage(), "group", gkey);
                    if (!memBg.empty()) DICE_LOG_DEBUG_M("AI 记忆", "[{}] 注入群摘要：\n{}", gkey, memBg);
                    if (dice::aimemory::longEnabled(configMgr) && (!focus.recall || !focus.recall->empty())) {
                        auto facts = dice::aimemory::retrieveFacts(configMgr, db.getChatStorage(), "group", gkey,
                            focus.recall.value_or(dice::aichat::recallQuery(turnQuery, ctx)));
                        if (!facts.empty()) {
                            std::string fb = "\xe7\x9b\xb8\xe5\x85\xb3\xe8\xae\xb0\xe5\xbf\x86\xef\xbc\x9a\n";  // 相关记忆：
                            for (auto& f : facts) fb += "- " + f + "\n";
                            memBg = memBg.empty() ? fb : (memBg + "\n" + fb);
                        }
                    }
                    if (dice::aimemory::longConf(configMgr).value("enabled", false))
                        memBg += dice::aimemory::glossary(db.getChatStorage(), gkey, turnQuery);
                    // 阶段E：NPC 命中时用其人设/模型覆盖，否则走默认骰娘对话。
                    // A1：NPC 开了情绪记忆时，注入对该玩家的当前关系（好感/情绪）。
                    nlohmann::json npcMood = nlohmann::json::object();
                    if (npcHit && npc.moodEnabled && !roomReply)
                        npcMood = dice::ainpc::getMood(db.getChatStorage(), gkey, npc.id, recipient.senderId);
                    std::string sysOv = npcHit ? dice::ainpc::systemPrompt(npc, npcMood, roomReply ? "全群" : subject.sender) : std::string();
                    std::string modelOv = npcHit ? npc.modelId : std::string();
                    // 知识库：FAQ 命中直接回复（不调用模型）；否则把高分段落作为参考资料注入。
                    std::string kbText;
                    if (dice::kb::enabled(configMgr)) {
                        auto kr = kbSearch(recipient, turnQuery, std::nullopt);
                        if (kr.faq && !npcHit && quotedId.empty() && batch.size() == 1) {
                            DICE_LOG_INFO_M("AI 知识库", "{} FAQ 直答「{}」（相似度 {:.2f}），不调用模型：{}", dice::ai::traceContext(), kr.faq->title, kr.faq->coverage, kr.faq->text);
                            std::string rep = !roomReply && dice::aichat::replyAt(configMgr)
                                ? ("[CQ:at,qq=" + recipient.senderId + "] " + kr.faq->text) : kr.faq->text;
                            if (!maySend(kr.faq->text)) return Action::Skip;
                            finishReply(recipient, rep, "", "", "", {}, lnk, dice::ContentFormat::kPlainText, roomReply);
                            return Action::Reply;
                        }
                        kbText = dice::kb::KnowledgeBase::buildContext(kr.hits, dice::kb::optionsFrom(dice::kb::conf(configMgr)).maxChars);
                    }
                    std::string aiReply = dice::aichat::generate(configMgr, ctx, subject.sender,
                        subject.text, memBg, toolExec, sysOv, modelOv, kbText, subject.image, audience, &subject);
                    if (aiReply.empty() || !maySend(aiReply)) return Action::Skip;
                    std::string rep = !roomReply && dice::aichat::replyAt(configMgr)
                        ? ("[CQ:at,qq=" + recipient.senderId + "] " + aiReply) : aiReply;
                    // AI 对话回复不带一次性路由状态（无引用覆写/转发节点），类别为空 →
                    // finishReply 内的润色/翻译自然跳过（本就是 AI 生成，无需再加工）。
                    finishReply(recipient, rep, "", "", "", {}, lnk, dice::ContentFormat::kPlainText, roomReply);
                    // A1：互动结束后评估好感变化并写回（已在后台线程，先发后评不拖回复）。
                    if (npcHit && npc.moodEnabled && !roomReply && std::all_of(batch.begin(), batch.end(),
                            [&](const auto& m) { return m.senderId == msgC.senderId; }))
                        dice::ainpc::updateMood(configMgr, db.getChatStorage(), npc, gkey,
                            msgC.senderId, senderNick, turnQuery, aiReply);
                    return Action::Reply;
                };
                if (!turns.offer(room, msg, std::move(job), observation))
                    DICE_LOG_INFO_M("AI 对话", "群 {} 待处理发言过多，本条未加入。", msg.targetId);
            }
        }

        // Triggered broadcast: a pending announcement, delivered ONCE per group as
        // a SEPARATE plain group message (not a quoted reply), only when the group
        // actually triggered the bot. Not mass-sent → avoids spam/ban.
        std::string broadcast;
        if (!disabled && !reply.empty() && !msg.fromSelf && msg.type == dice::MessageType::kGroup && !msg.targetId.empty())
            broadcast = dice::BroadcastManager::instance().takeFor(msg.platform + ":" + msg.targetId);

        // Auto-build the player's profile. Only built-in/rule-pack commands and
        // JS/Lua command matches count; custom replies, non-command hooks and AI
        // conversation are ordinary chat and must not grant usage-based approval.
        if (!msg.fromSelf) cmdRouter.recordPlayerActivity(msg, didCommand);
        // “活跃” = 本群最近用过指令（与 recordPlayerActivity 同口径）。
        // 这样定时任务的 inactive>=N 条件表示“N 天无指令”，纯聊天不计入，符合“无指令退群”语义。
        if (msg.type == dice::MessageType::kGroup && !msg.targetId.empty() && didCommand)
            cmdRouter.markGroupActive(msg.platform, msg.targetId, msg.adapterId,
                msg.extra.is_object() ? msg.extra.value("__identity_native_target", msg.targetId) : msg.targetId);
        // Transcript recording obeys the overall and log switches, preserving the session.
        // recordIncoming/recordBotReply enforce active-log and hard-lock checks.
        // 操作者手打的自控消息（fromSelf 且已过自回声去重）视同正常消息记录；
        // 骰娘自己的回复回声不会到这里。
        // 只记入站；骰娘回复待润色/翻译定稿后在 finishReply 里记（recordBotReply）。
        cmdRouter.recordIncoming(msg);
        // Feed the web "模拟聊天" live window (incoming line + bot reply + broadcast).
        if ((msg.type == dice::MessageType::kGroup && !msg.targetId.empty())
            || (msg.type == dice::MessageType::kPrivate && !msg.senderId.empty())) {
            recordChatWindow(msg);
            // 阶段B/C：后台折叠 —— 存完消息后异步更新本群记忆（滚动摘要 + 抽取持久事实，
            // 攒够一批才真正调模型，天然限频）。放后台线程避免阻塞消息处理。默认全关。
            if ((dice::aimemory::shortEnabled(configMgr) || dice::aimemory::longEnabled(configMgr))
                && cmdRouter.aiEnabledForGroup(msg.platform, msg.targetId, msg.adapterId)      // 本账号在本群关 AI 则不建记忆
                && cmdRouter.aiWhitelistOk(msg.platform, msg.targetId, true)) { // AI 白名单模式
                std::string plat = msg.platform, gid = msg.targetId;
                std::thread([&configMgr, &db, plat, gid]() {
                    try { dice::aimemory::maybeFold(configMgr, db.getChatStorage(), plat, gid); }
                    catch (...) { DICE_LOG_EXCEPTION("AI memory background update"); }
                }).detach();
            }
        }
        // ── 投递回复 ── 需要 AI 后处理（润色/翻译命中覆盖范围）时走后台线程，
        // 消息线程立即空出来处理下一条；否则原地执行（无 AI 时零行为差异）。
        if (!reply.empty() || !broadcast.empty()) {
            if (requestedDelay.milliseconds) {
                const auto luaGeneration=luaMod.callbackGeneration(), jsGeneration=jsMod.callbackGeneration();
                const bool alreadyDisabled=cmdRouter.isGroupDisabled(msg);
                // A group can disable one plugin without reloading its VM.
                // Conservatively cancel old prepared replies when these
                // authority settings change; do not rerun the original command.
                auto permissionsFor = [&cmdRouter, &configMgr](const dice::Message& context) {
                    const auto group = context.type == dice::MessageType::kPrivate ? std::string() : context.targetId;
                    const auto settings = dice::scoped_settings::resolveSection(
                        configMgr.getAll(), "dice", context.platform, context.adapterId);
                    return nlohmann::json{
                        {"plugins", cmdRouter.isPluginAllowedInGroup(context.platform, group, context.adapterId)},
                        {"pluginsOff", cmdRouter.disabledPluginsInGroup(context.platform, group, context.adapterId)},
                        {"repliesOff", cmdRouter.isReplyDisabledFor(context.platform, group, context.adapterId)},
                        {"rule", cmdRouter.getGroupSettingFor(context.platform, group, "ruleSystem", context.adapterId)},
                        {"silent", settings.value("silent_global", false)},
                        {"trust", cmdRouter.legacyTrustLevel(context)}
                    }.dump();
                };
                const auto sourceAdapter=adapterMgr.getAdapter(msg.adapterId);
                const dice::DeferredReplyAuthority authority{sourceAdapter,
                    sourceAdapter ? sourceAdapter->getLoginId() : std::string(), permissionsFor(msg)};
                size_t bytes=reply.size()+broadcast.size()+msg.content.size()+msg.rawContent.size()+msg.extra.dump().size();
                bytes+=authority.account.size()+authority.permissions.size();
                for (const auto& node : fwdNodes) bytes+=node.size();
                const bool queued=deferredReplies.post(requestedDelay.milliseconds,bytes,
                    [finishReply, &adapterMgr, &cmdRouter, &luaMod, &jsMod, luaGeneration, jsGeneration,
                     alreadyDisabled, authority, permissionsFor, msg, reply, broadcast, aiCat, quoteId, fwdNodes, linkReplyOk, replyFormat] {
                        const auto adapter=adapterMgr.getAdapter(msg.adapterId);
                        if (!adapter || adapter->platform()!=msg.platform || !adapter->isConnected()
                            || !authority.matches(adapter, adapter->getLoginId(), permissionsFor(msg))
                            || cmdRouter.isBlocked(msg) || cmdRouter.isGroupLocked(msg)
                            || (!alreadyDisabled && cmdRouter.isGroupDisabled(msg)
                                && !(cmdRouter.listenAtWhenOff(msg) && dice::CommandRouter::isAtSelf(msg)))
                            || luaGeneration!=luaMod.callbackGeneration() || jsGeneration!=jsMod.callbackGeneration()) {
                            DICE_LOG_INFO_M("模板", "已取消延后回复：来源已停用、连接已失效、权限已变化或插件已重载。");
                            return;
                        }
                        finishReply(msg,reply,broadcast,aiCat,quoteId,fwdNodes,linkReplyOk,replyFormat);
                    });
                if (queued) DICE_LOG_INFO_M("模板", "回复已加入异步等待队列，将在 {} 毫秒后投递。",requestedDelay.milliseconds);
                else DICE_LOG_WARN_M("模板", "延后回复队列已满或调度失败，本次回复未发送。");
                return;
            }
            bool needBg = !msg.fromSelf && !reply.empty()
                && ((dice::aipolish::enabled(configMgr) && dice::aipolish::covers(configMgr, aiCat))
                 || (dice::aitrans::enabled(configMgr) && dice::aitrans::covers(configMgr, aiCat)
                     && !cmdRouter.aiLangFor(msg).empty()));
            if (needBg) {
                bool lnk = linkReplyOk;
                auto job = [finishReply, msg, reply, broadcast, aiCat, quoteId, fwdNodes, lnk, replyFormat]() {
                    finishReply(msg, reply, broadcast, aiCat, quoteId, fwdNodes, lnk, replyFormat);
                };
                if (!dice::aiwork::Worker::instance().post(std::move(job))) {
                    // AI 队列堵死（持续超时）→ 跳过润色/翻译（类别传空即跳过）直接发，
                    // 保证指令回复永远送达。
                    DICE_LOG_INFO("AI \xe9\x98\x9f\xe5\x88\x97\xe5\xb7\xb2\xe6\xbb\xa1\xef\xbc\x8c\xe8\xb7\xb3\xe8\xbf\x87\xe6\xb6\xa6\xe8\x89\xb2/\xe7\xbf\xbb\xe8\xaf\x91\xe7\x9b\xb4\xe6\x8e\xa5\xe5\x8f\x91\xe9\x80\x81");  // 队列已满，跳过润色/翻译直接发送
                    finishReply(msg, reply, broadcast, "", quoteId, fwdNodes, linkReplyOk, replyFormat);
                }
            } else {
                finishReply(msg, reply, broadcast, aiCat, quoteId, fwdNodes, linkReplyOk, replyFormat);
            }
        }
    };

    // OneBot 在接收线程投递查询响应。首次遇到只有账号的玩家时，让后台线程
    // 查询单个成员，再走同一条消息处理路径。超时、查询失败或队列满仍照常处理。
    auto memberLookups = std::make_shared<dice::BoundedExecutor>(8);
    // 平台确认送达的出站消息（定时任务、欢迎词、插件、指令回复、面板发送……）记入聊天窗口。
    adapterMgr.onOutgoing([recordChatWindow](const dice::Message& msg) {
        if ((msg.type == dice::MessageType::kGroup || msg.type == dice::MessageType::kPrivate) && !msg.targetId.empty())
            recordChatWindow(msg);
    });
    adapterMgr.onMessage([memberLookups, processMessage, recordChatWindow, &adapterMgr, &cmdRouter](const dice::Message& msg) {
        // 自响应关闭时骰娘账号在其他客户端发的消息：只进聊天窗口，不当指令处理。
        if (msg.recordOnly) {
            if ((msg.type == dice::MessageType::kGroup && !msg.targetId.empty())
                || (msg.type == dice::MessageType::kPrivate && !msg.targetId.empty()))
                recordChatWindow(msg);
            return;
        }
        const auto target = cmdRouter.unresolvedMentionTarget(msg);
        const bool needsRole = cmdRouter.needsSenderRole(msg);
        if (!target.empty() || needsRole) {
            const auto adapter = adapterMgr.getAdapter(msg.adapterId);
            // 缺称呼只影响显示，等 0.8 秒即可；缺身份会误拒管理员，大群查得慢，多等一会儿。
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(needsRole ? 3000 : 800);
            if (adapter && adapter->isConnected() && memberLookups->submit(
                [adapter, &adapterMgr, processMessage, routed = msg, target, needsRole, deadline,
                 account = adapter->getLoginId(), context = dice::activeProcessingContext]() mutable {
                    dice::ProcessingScope scope(context);
                    const auto current = [&] {
                        return adapterMgr.getAdapter(routed.adapterId) == adapter && adapter->isConnected()
                            && adapter->getLoginId() == account;
                    };
                    if (!current()) return;
                    const auto query = [&](const std::string& user) {
                        const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                            deadline - std::chrono::steady_clock::now()).count();
                        return remaining <= 0 ? nlohmann::json() : adapter->invokeAction("get_group_member_info",
                            {{"group_id", *dice::positiveQQId(routed.targetId)}, {"user_id", *dice::positiveQQId(user)}},
                            static_cast<int>(remaining));
                    };
                    if (needsRole) try {
                        const auto role = dice::onebot_members::queriedRole(query(routed.senderId), routed.targetId, routed.senderId);
                        if (!role.empty()) {
                            adapter->observeMemberRole(routed.targetId, routed.senderId, role);
                            routed.extra["role"] = role;
                        }
                    } catch (...) { DICE_LOG_EXCEPTION("查询发送者的群身份失败"); }
                    if (!target.empty()) try {
                        const auto member = query(target);
                        if (const auto role = dice::onebot_members::queriedRole(member, routed.targetId, target); !role.empty())
                            adapter->observeMemberRole(routed.targetId, target, role);
                        const auto name = dice::onebot_members::queriedName(member, routed.targetId, target);
                        if (!name.empty()) routed.extra["atNames"][target] = name;
                    } catch (...) { DICE_LOG_EXCEPTION("查询被提及的群成员名称失败"); }
                    if (current()) processMessage(routed);
                })) return;
        }
        processMessage(msg);
    });

    // Non-message events: 入群欢迎词、被加好友欢迎、加好友/加群条件自动同意。
    auto licenseLookups = std::make_shared<dice::BoundedExecutor>(32);
    adapterMgr.onEvent([licenseLookups, &deferredReplies, &adapterMgr, &configMgr, &i18n, &localeResolver, &cmdRouter, &jsMod, &luaMod, &db, &replyManager, replyFallback](const dice::BotEvent& e) {
        using ET = dice::EventType;
        const auto eventName = e.type == ET::kGroupIncrease ? "入群欢迎" : e.type == ET::kFriendAdd ? "好友欢迎"
            : e.type == ET::kFriendRequest ? "好友申请" : e.type == ET::kGroupRequest ? "入群申请"
            : e.type == ET::kPoke ? "戳一戳" : e.type == ET::kGroupRecall ? "消息撤回" : "群事件";
        dice::ProcessingScope eventScope(dice::ProcessingSource{"系统事件", eventName, "", ""}, "平台事件");
        nlohmann::json cfgAll = configMgr.getAll();
        auto a = adapterMgr.getAdapter(e.adapterId);
        if (!a) return;
        dice::Message eventContext;
        eventContext.type = e.groupId.empty() ? dice::MessageType::kPrivate : dice::MessageType::kGroup;
        eventContext.platform = e.platform; eventContext.adapterId = e.adapterId;
        eventContext.targetId = e.groupId;
        eventContext.senderId = dice::eventTriggerUserId(e);
        // Copy first: the callback receives a const event, and an unattributed
        // kick after our own leave request must be shown to plugins as a leave.
        dice::BotEvent observed = e;
        dice::notice::reconcileOwnLeaveEcho(observed);
        if (jsMod.ready() && !cmdRouter.isGroupDisabled(eventContext)) jsMod.handleEvent(observed);
        auto runLegacyHook = [&](const std::string& hook, nlohmann::json* result = nullptr) {
            if (cmdRouter.isBlocked(eventContext) || cmdRouter.isGroupDisabled(eventContext)
                || !cmdRouter.groupFeatureEnabled(eventContext, "plugin")) return false;
            nlohmann::json context = {{"platform", e.platform}, {"adapterId", e.adapterId}, {"uid", eventContext.senderId}, {"gid", e.groupId},
                {"operator", e.operatorId}, {"selfId", e.selfId}, {"fromMsg", e.comment}, {"fromUser", eventContext.senderId},
                {"fromGroup", e.groupId}, {"flag", e.flag}, {"subType", observed.subType}, {"time", std::time(nullptr)}, {"extra", observed.extra}};
            const bool blocked = luaMod.dispatchHook(hook, context);
            if (result) *result = std::move(context);
            return blocked;
        };
        std::string legacyRequestOutcome, legacyRequestReason;
        // 返回 true：这条申请已由插件决定，或插件要求留给骰主处理。
        auto legacyRequestVeto = [&](bool friendRequest) {
            legacyRequestOutcome = "等待人工处理"; legacyRequestReason = "插件阻止了自动审批，未提交同意或拒绝";
            nlohmann::json context;
            const bool blocked = runLegacyHook(friendRequest ? "FriendRequest" : "GroupRequest", &context);
            if (context.is_object() && context.contains("@dice_event_failed") && context["@dice_event_failed"] == true) {
                legacyRequestReason = "插件审批钩子执行失败，未提交同意或拒绝";
                DICE_LOG_WARN_M("Lua 插件", "旧模组审批钩子执行失败，本次申请保留人工处理。"); return true;
            }
            const auto approval = context.is_object() ? context.value("approval", nlohmann::json()) : nlohmann::json();
            const auto action = dice::legacyRequestAction(blocked, approval.is_boolean() ? std::optional<bool>(approval.get<bool>()) : std::nullopt);
            if (action == dice::LegacyRequestAction::kContinueHost) return false;
            if (action == dice::LegacyRequestAction::kLeavePending) return true;
            const bool approve = action == dice::LegacyRequestAction::kApprove;
            if (friendRequest) a->setFriendRequest(e.flag, approve);
            else a->setGroupRequest(e.flag, e.subType, approve, "");
            legacyRequestOutcome = approve ? "已提交自动同意" : "已提交自动拒绝";
            legacyRequestReason = approve ? "插件审批明确同意；等待平台处理结果" : "插件审批明确拒绝；等待平台处理结果";
            return true;
        };

        nlohmann::json diceSettings = dice::scoped_settings::resolveSection(
            cfgAll, "dice", a->platform(), e.adapterId);
        // 事件开关按帐号 > 适配器 > 全局解析。
        auto diceFlag = [&](const char* k, bool def) {
            return diceSettings.value(k, def);
        };
        auto diceStr = [&](const char* k) -> std::string {
            return diceSettings.value(k, std::string());
        };
        nlohmann::json ev = dice::poke_reply::resolveEvents(cfgAll, a->platform(), e.adapterId);

        // 从适配器成员缓存取用户显示名（群名片 > QQ昵称 > userid）。
        // 解析昵称：群名片 > QQ昵称 > 记录的昵称 > QQ号（用户规范）。类型安全：user_id
        // 在 OneBot 里可能是数字或字符串，统一转字符串比较，避免 json value 类型不匹配抛异常。
        auto resolveUserNick = [&](const std::string& uid, const std::string& gid) -> std::string {
            if (uid.empty() || uid == "0") return {};
            if (e.platform == "qq_official" && a) {
                const auto field = uid == e.userId ? "user_name" : uid == e.operatorId ? "operator_name" : "";
                if (*field && e.extra.is_object()) {
                    const auto it = e.extra.find(field);
                    if (it != e.extra.end() && it->is_string() && !it->get_ref<const std::string&>().empty()) return it->get<std::string>();
                }
                const auto cached = a->getUserName(uid, gid);
                if (!cached.empty()) return cached;
                // 官机已经在查询邀请人，无需为这条通知再拉取全群成员。
                if (e.type == ET::kGroupIncrease && e.userId == e.selfId && uid == e.operatorId)
                    return cmdRouter.lookupNick(e.platform, uid);
            }
            if (a) {
                const auto cached = a->cachedUserName(uid, gid);
                if (!cached.empty() && cached != uid) return cached;
            }
            if (!gid.empty() && a) {
                try {
                    nlohmann::json members = a->getMembers(gid);
                    for (auto& m : members) {
                        if (!m.is_object() || !m.contains("user_id")) continue;
                        std::string mid = m["user_id"].is_string() ? m["user_id"].get<std::string>()
                                        : m["user_id"].is_number() ? std::to_string(m["user_id"].get<long long>()) : "";
                        if (mid != uid) continue;
                        std::string c = m.value("card", std::string());      // 群名片
                        if (!c.empty()) return c;
                        std::string nn = m.value("nickname", std::string());  // QQ昵称
                        if (!nn.empty()) return nn;
                        break;
                    }
                } catch (...) {}
            }
            return cmdRouter.lookupNick(e.platform, uid);   // 记录的昵称，最终回退 QQ号
        };
        // 通知里显示「名字(号码)」；名字未知（未入群/无档案）回退纯号码。
        auto userLabel = [&](const std::string& uid) -> std::string {
            if (uid.empty()) return uid;
            return dice::notice::named(resolveUserNick(uid, e.groupId), uid);
        };
        auto groupNameForNotice = [&](const std::string& gid) {
            std::string name = a ? a->cachedGroupName(gid) : std::string();
            if ((name.empty() || name == gid) && e.extra.is_object()) {
                const auto value = e.extra.find("group_name");
                if (value != e.extra.end() && value->is_string()) name = value->get<std::string>();
            }
            if (name.empty() || name == gid) name = cmdRouter.groupSettingValue(e.platform, gid, "name", e.adapterId);
            return name;
        };
        auto reportRequest = [&](const std::string& outcome, const std::string& reason) {
            cmdRouter.notifyMasters(dice::notice::requestDecision(e, resolveUserNick(e.userId, e.groupId),
                groupNameForNotice(e.groupId), outcome, reason), e.adapterId);
        };

        // Locale for this group/user (for default greetings).
        dice::Message lm;
        lm.platform = e.platform;
        lm.type = e.groupId.empty() ? dice::MessageType::kPrivate : dice::MessageType::kGroup;
        lm.targetId = e.groupId.empty() ? e.userId : e.groupId;
        lm.senderId = e.userId;
        lm.senderName = resolveUserNick(e.userId, e.groupId);
        lm.adapterId = e.adapterId;
        lm.selfId = e.selfId;
        dice::Locale loc = localeResolver.resolve(lm);

        // ── 聊天记录持久化 —— 撤回标注 / 历史消息回流入库 ──
        if (e.type == ET::kGroupUpload) {
            // 群文件上传 → 记入模拟聊天 + chat.db（[CQ:file,...] 供前端渲染
            // 成文件条目，点击经 /api/groups/.../file-url 取下载链）。
            if (e.groupId.empty()) return;
            nlohmann::json f = e.extra.contains("file") && e.extra["file"].is_object()
                ? e.extra["file"] : nlohmann::json::object();
            std::string line = "[CQ:file,name=" + f.value("name", std::string())
                + ",id=" + f.value("id", std::string())
                + ",busid=" + f.value("busid", std::string())
                + ",size=" + f.value("size", std::string()) + "]";
            std::string who = e.userId.empty() ? "?" : e.userId;
            std::string key = e.platform + ":" + e.groupId;
            dice::GroupChatLog::instance().add(key, who, e.userId, line, false, {}, e.adapterId);
            if (auto* cst = dice::chat_persistence::enabledFor(configMgr, cmdRouter, e.platform, e.adapterId, e.groupId)
                    ? db.getChatStorage() : nullptr) {
                try {
                    dice::ChatMsgRow r;
                    r.platform = e.platform; r.adapterId = e.adapterId; r.groupId = e.groupId; r.userId = e.userId;
                    r.sender = who; r.content = line; r.self = 0;
                    r.time = static_cast<int64_t>(std::time(nullptr));
                    cst->insert(r);
                } catch (...) {}
            }
            DICE_LOG_INFO_M("群管理", "事件： 群 {} 文件上传 {} by {}", e.groupId, f.value("name", std::string()), e.userId);
            runLegacyHook("GroupUpload");
            return;
        }
        if (e.type == ET::kGroupRecall) {
            std::string mid;
            try {
                if (e.extra.contains("message_id") && e.extra["message_id"].is_string()) mid = e.extra["message_id"].get<std::string>();
                else if (e.extra.contains("message_id") && e.extra["message_id"].is_number_integer()) mid = std::to_string(e.extra["message_id"].get<int64_t>());
            } catch (...) {}
            if (mid.empty() || e.groupId.empty()) return;
            dice::GroupChatLog::instance().markRecalled(e.platform + ":" + e.groupId, mid);
            int logRemoved = 0;
            if (auto* cst = db.getChatStorage()) try {
                namespace orm = sqlite_orm;
                auto rows = cst->get_all<dice::ChatMsgRow>(orm::where(
                    orm::c(&dice::ChatMsgRow::platform) == e.platform and
                    orm::c(&dice::ChatMsgRow::groupId) == e.groupId and
                    orm::c(&dice::ChatMsgRow::msgId) == mid));
                for (auto r : rows) { r.recalled = 1; cst->update(r); }
            } catch (...) {}
            if (auto* lst = db.getLogStorage()) try {
                namespace orm = sqlite_orm;
                const auto logs = lst->get_all<dice::GameLogRow>(orm::where(
                    orm::c(&dice::GameLogRow::groupId) == e.groupId));
                for (const auto& log : logs) {
                    const auto condition = orm::where(
                        orm::c(&dice::GameLogMessageRow::logId) == log.id and
                        orm::c(&dice::GameLogMessageRow::messageId) == mid);
                    const int removed = static_cast<int>(lst->count<dice::GameLogMessageRow>(condition));
                    if (removed > 0) lst->remove_all<dice::GameLogMessageRow>(condition);
                    logRemoved += removed;
                }
            } catch (...) {}
            DICE_LOG_INFO_M("群管理", "事件： 群 {} 消息 {} 已撤回：聊天记录标注，游戏日志移除 {} 条", e.groupId, mid, logRemoved);
            runLegacyHook("GroupRecall");
            return;
        }
        if (e.type == ET::kGroupHistory) {
            if (!dice::chat_persistence::enabledFor(configMgr, cmdRouter, e.platform, e.adapterId, e.groupId)) {
                // 未保存聊天记录：历史消息只载入模拟聊天的内存窗口（按时间排列、按消息号去重）。
                int kept = 0;
                const std::string key = e.platform + ":" + e.groupId;
                if (e.extra.contains("messages") && e.extra["messages"].is_array()) {
                    for (const auto& m : e.extra["messages"]) {
                        if (!m.is_object()) continue;
                        auto field = [&](const char* k) -> std::string {
                            if (!m.contains(k) || m[k].is_null()) return "";
                            if (m[k].is_string()) return m[k].get<std::string>();
                            if (m[k].is_number_integer()) return std::to_string(m[k].get<int64_t>());
                            return "";
                        };
                        const std::string uid = field("user_id");
                        std::string sender;
                        if (m.contains("sender") && m["sender"].is_object()) {
                            sender = m["sender"].value("card", std::string());
                            if (sender.empty()) sender = m["sender"].value("nickname", std::string());
                        }
                        std::string content = m.value("raw_message", std::string());
                        if (content.empty() && m.contains("message") && m["message"].is_string())
                            content = m["message"].get<std::string>();
                        if (content.empty()) continue;
                        const int64_t time = m.contains("time") && m["time"].is_number_integer() ? m["time"].get<int64_t>() : 0;
                        dice::GroupChatLog::instance().addHistory(key, sender.empty() ? uid : sender, uid, content,
                            !e.selfId.empty() && uid == e.selfId, field("message_id"), time, e.adapterId);
                        ++kept;
                    }
                }
                DICE_LOG_INFO_M("群管理", "事件： 群 {} 历史消息载入模拟聊天 {} 条", e.groupId, kept);
                return;
            }
            auto* cst = db.getChatStorage();
            if (!cst) return;
            int added = 0;
            try {
                namespace orm = sqlite_orm;
                const auto& msgs = e.extra["messages"];
                for (const auto& m : msgs) {
                    if (!m.is_object()) continue;
                    auto sfield = [&](const char* k) -> std::string {
                        if (!m.contains(k) || m[k].is_null()) return "";
                        if (m[k].is_string()) return m[k].get<std::string>();
                        if (m[k].is_number_integer()) return std::to_string(m[k].get<int64_t>());
                        return "";
                    };
                    std::string mid = sfield("message_id");
                    if (mid.empty()) continue;
                    // 去重：该消息已入库（含实时记录的）则跳过。
                    int dup = (int)cst->count<dice::ChatMsgRow>(orm::where(
                        orm::c(&dice::ChatMsgRow::platform) == e.platform and
                        orm::c(&dice::ChatMsgRow::groupId) == e.groupId and
                        orm::c(&dice::ChatMsgRow::msgId) == mid));
                    if (dup > 0) continue;
                    dice::ChatMsgRow r;
                    r.platform = e.platform; r.adapterId = e.adapterId; r.groupId = e.groupId; r.msgId = mid;
                    r.userId = sfield("user_id");
                    if (m.contains("sender") && m["sender"].is_object()) {
                        r.sender = m["sender"].value("card", std::string());
                        if (r.sender.empty()) r.sender = m["sender"].value("nickname", std::string());
                    }
                    if (r.sender.empty()) r.sender = r.userId;
                    // raw_message 保留 CQ 码（前端渲染图片）；缺失时退 message 的字符串形式
                    r.content = m.value("raw_message", std::string());
                    if (r.content.empty() && m.contains("message") && m["message"].is_string())
                        r.content = m["message"].get<std::string>();
                    r.self = (!e.selfId.empty() && r.userId == e.selfId) ? 1 : 0;
                    r.time = m.value("time", (int64_t)0);
                    if (r.time == 0) r.time = static_cast<int64_t>(std::time(nullptr));
                    int64_t hid = cst->insert(r);
                    // 历史消息里的远端图片也本地化（拉历史时 rkey 通常仍新鲜）。
                    if (hid > 0 && dice::chatimg::hasRemoteImage(r.content)) {
                        std::string cap = r.content;
                        std::thread([&db, hid, cap]() {
                            try {
                            std::string local = dice::chatimg::localize(cap);
                            if (local == cap) return;
                            if (auto* c = db.getChatStorage()) {
                                try { auto row = c->get<dice::ChatMsgRow>(hid); row.content = local; c->update(row); }
                                catch (...) { DICE_LOG_EXCEPTION("history image database update"); }
                            }
                            } catch (...) { DICE_LOG_EXCEPTION("history image localization"); }
                        }).detach();
                    }
                    ++added;
                }
            } catch (...) {}
            DICE_LOG_INFO_M("群管理", "事件： 群 {} 历史消息入库 {} 条", e.groupId, added);
            return;
        }

        if (e.type == ET::kGroupIncrease) {
            if (e.userId == e.selfId) {
                // 云黑群组: bot was pulled into a blacklisted group → say so and leave.
                if (cmdRouter.isGroupBanned(e.groupId)) {
                    a->sendGroupMessage(e.groupId, cmdRouter.applySelf(lm, i18n.tr(loc, "event.blacklist_group")));
                    cmdRouter.requestGroupLeave(a, e.groupId, "黑名单群自动退群", "blacklist_leave", "目标群在黑名单中");
                    DICE_LOG_INFO_M("群管理", "事件： leaving blacklisted group {} on join", e.groupId);
                    return;
                }
                // 非好友强拉兜底：人少的群可不经审批直接把 bot 拉进来（无 request 事件），
                // 开启「拒绝非好友邀请」时按拉人者(operator，缺失则回退已记录的邀请人)判定，
                // 非好友 → 提示后立即退群。Master/白名单豁免；好友列表未同步时放行。
                if (ev.value("group_invite_reject_nonfriend", false)) {
                    std::string puller = e.operatorId;
                    if (puller.empty())
                        puller = cmdRouter.groupSettingValue(e.platform, e.groupId, "inviter", e.adapterId);
                    if (!puller.empty() && puller != e.selfId
                        && !cmdRouter.isMasterUser(e.platform, puller)
                        && !cmdRouter.isUserWhitelisted(puller)) {
                        auto fl = a->getFriendList();
                        bool isFriend = fl.empty();   // 空=未知 → 放行
                        for (const auto& f : fl) if (f == puller) { isFriend = true; break; }
                        if (!isFriend) {
                            a->sendGroupMessage(e.groupId,
                                cmdRouter.applySelf(lm, i18n.tr(loc, "event.nonfriend_group_leave")));
                            cmdRouter.requestGroupLeave(a, e.groupId, "拒绝非好友邀请规则", "nonfriend_leave", "非好友" + userLabel(puller) + "将骰娘拉入群");
                            DICE_LOG_INFO_M("群管理", "事件： 非好友 {} 强拉入群 {} → 自动退群", puller, e.groupId);
                            return;
                        }
                    }
                }
                const bool wasRemoved = cmdRouter.groupSettingValue(e.platform, e.groupId, "__removed", e.adapterId) == "1";
                // A genuine rejoin, unlike cached lists/in-flight messages, may
                // restore this account without reviving another bot's record.
                dice::group_management::restoreRecord(*db.getStorage(), e.adapterId, e.platform, e.groupId,
                    e.extra.value("__identity_native_target", e.groupId));
                if (wasRemoved) {
                    cmdRouter.setGroupSettingFor(e.platform, e.groupId, "enabled", "1", e.adapterId);
                    DICE_LOG_INFO_M("群管理", "事件： 群 {} 重新加入，已清除移除标记（记录可重建）", e.groupId);
                }
                // 直接被拉进群（无邀请事件）时，operator 即邀请人
                // 已有邀请人记录时不覆盖。
                if (!e.operatorId.empty() &&
                    cmdRouter.groupSettingValue(e.platform, e.groupId, "inviter", e.adapterId).empty())
                    cmdRouter.setGroupSettingFor(e.platform, e.groupId, "inviter", dice::eventInviterId(e), e.adapterId);
                // 群名关键词自动退群：邀请/入群事件不含群名，入群后靠反查暖缓存，
                // 延迟数秒按群名判关键词（空白分隔多词，任一命中）→ 提示 + 退群 + 通知骰主。
                {
                    std::string kws = ev.value("group_name_keyword_leave", std::string());
                    if (!kws.empty()) {
                        auto aw = std::weak_ptr<dice::IAdapter>(a);
                        std::string gid = e.groupId, plat = e.platform, evAid = e.adapterId;
                        drogon::app().getLoop()->runAfter(5.0,
                            [aw, gid, plat, evAid, kws, loc, &cmdRouter, &i18n]() {
                            auto ad = aw.lock(); if (!ad || !ad->isConnected()) return;
                            std::string gname = ad->getGroupName(gid);
                            if (gname.empty() || gname == gid) {
                                // 缓存未暖 → 此处跑在 drogon 主 loop，不是 WS 线程，
                                // 同步 invokeAction 安全（echo 由 WS 线程兑现）。
                                long long g = 0; try { g = std::stoll(gid); } catch (...) {}
                                auto r = ad->invokeAction("get_group_info",
                                    {{"group_id", g}, {"no_cache", true}}, 5000);
                                if (r.is_object() && r.contains("data") && r["data"].is_object())
                                    gname = r["data"].value("group_name", std::string());
                            }
                            if (gname.empty() || gname == gid) return;   // 名字拿不到 → 放行
                            std::istringstream ss(kws); std::string kw, hitKw;
                            while (ss >> kw)
                                if (!kw.empty() && gname.find(kw) != std::string::npos) { hitKw = kw; break; }
                            if (hitKw.empty()) return;
                            dice::Message lm2;
                            lm2.platform = plat; lm2.type = dice::MessageType::kGroup; lm2.targetId = gid;
                            ad->sendGroupMessage(gid, cmdRouter.applySelf(lm2,
                                i18n.tr(loc, "event.keyword_group_leave")));
                            cmdRouter.requestGroupLeave(ad, gid, "群名关键词规则", "keyword_leave", "群名「" + gname + "」包含关键词「" + hitKw + "」");
                            DICE_LOG_INFO_M("群管理", "事件： 群 {}({}) 名称含关键词「{}」→ 自动退群", gname, gid, hitKw);
                        });
                    }
                }
                // Bot itself was added to a group → greet + refresh group cache.
                if (!e.selfId.empty() && !e.groupId.empty() && !e.adapterId.empty()) {
                    auto actor = eventContext;
                    actor.selfId = e.selfId;
                    actor.extra = e.extra.is_object() ? e.extra : nlohmann::json::object();
                    actor.senderId = dice::notice::joinInviter(e);
                    // Do not treat an approving admin or a historical inviter as this join's inviter.
                    if (e.platform == "qq_official")
                        actor.extra["__identity_native_sender"] = actor.senderId == e.operatorId
                            ? actor.extra.value("__identity_native_operator", std::string()) : "";
                    if (!actor.senderId.empty() && ev.value("group_license_inviter", false))
                        cmdRouter.grantJoinedGroup(actor, "group_license_inviter");
                    if ((e.platform == "onebot_v11" || e.platform == "milky") &&
                        cmdRouter.licenseOption(actor, "group_license_admin") && cmdRouter.licenseState(actor) != "granted") {
                        const auto gid = dice::positiveQQId(e.groupId);
                        if (gid) {
                            const auto check = dice::utils::generateUuidV4();
                            cmdRouter.setGroupSettingFor(e.platform, e.groupId, "licenseRosterCheck", check, e.adapterId);
                            licenseLookups->submit([a, actor, check, gid, &adapterMgr, &cmdRouter]() mutable {
                                if (adapterMgr.getAdapter(actor.adapterId) != a || !a->isConnected()) return;
                                auto result = a->invokeAction("get_group_member_list", {{"group_id", *gid}, {"no_cache", true}}, 5000);
                                if (!result.is_object() || result.value("status", std::string()) != "ok" || result.value("retcode", -1) != 0) return;
                                const auto data = result.find("data");
                                if (data == result.end()) return;
                                const auto* rows = &*data;
                                if (rows->is_object() && rows->contains("members")) rows = &rows->at("members");
                                if (!rows->is_array()) return;
                                for (const auto& member : *rows) {
                                    if (!member.is_object()) continue;
                                    auto role = member.value("role", std::string());
                                    if (role != "owner" && role != "admin") continue;
                                    actor.senderId = dice::noticeId(member, "user_id");
                                    if (!dice::positiveQQId(actor.senderId) || !cmdRouter.licenseActorTrusted(actor)) continue;
                                    std::lock_guard lock(dice::groupPresenceMutex());
                                    if (adapterMgr.getAdapter(actor.adapterId) == a &&
                                        cmdRouter.groupSettingValue(actor.platform, actor.targetId, "licenseRosterCheck", actor.adapterId) == check)
                                        cmdRouter.grantJoinedGroup(actor, "group_license_admin");
                                    return;
                                }
                            });
                        }
                    }
                }
                a->refreshGroupList();
                const int maxGroupSize = diceSettings.value("max_group_size", 0);
                if (maxGroupSize > 0) {
                    auto weakAdapter = std::weak_ptr<dice::IAdapter>(a);
                    const std::string joinedGroup = e.groupId;
                    const std::string joinedAdapter = e.adapterId;
                    drogon::app().getLoop()->runAfter(6.0, [weakAdapter, joinedGroup, joinedAdapter,
                                                            maxGroupSize, &cmdRouter, &i18n, &localeResolver]() {
                        auto adapter = weakAdapter.lock(); if (!adapter || !adapter->isConnected()) return;
                        const int members = adapter->getGroupMemberCount(joinedGroup);
                        if (members <= maxGroupSize) return;
                        dice::Message lm;
                        lm.platform = adapter->platform(); lm.targetId = joinedGroup;
                        lm.type = dice::MessageType::kGroup; lm.adapterId = adapter->id();
                        const auto loc = localeResolver.resolve(lm);
                        const std::string reason = "当前群规模 " + std::to_string(members) + " 人，超过上限 "
                            + std::to_string(maxGroupSize) + " 人";
                        const std::string text = cmdRouter.applySelf(lm, i18n.tr(loc, "event.leave_oversize", {
                            {"size", std::to_string(members)}, {"limit", std::to_string(maxGroupSize)}}));
                        cmdRouter.sendGroupFarewellThenLeave(adapter, joinedGroup, text,
                            "群规模上限规则", "group_size_leave", reason);
                        DICE_LOG_INFO("自动清理群聊：群 {} 共 {} 人，超过最大群规模 {}，已发送退场消息并提交退群",
                                      joinedGroup, members, maxGroupSize);
                    });
                }
                dice::notice::LeaveIntents::instance().take(e.adapterId, e.platform, e.groupId);
                if (diceFlag("listen_group_add", true)) {
                    const auto inviter = dice::notice::joinInviter(e);
                    dice::notice::JoinNames names{groupNameForNotice(e.groupId), inviter, resolveUserNick(inviter, e.groupId)};
                    // 官机的名称查询是异步的。只延后缺名字的通知，不延迟欢迎语和入群钩子。
                    const bool wait = a && e.platform == "qq_official" && (names.missingGroup(e) || names.missingInviter());
                    if (!wait || !deferredReplies.post(1500, e.extra.dump().size() + 512,
                            [e, a, names, &adapterMgr, &cmdRouter, context = dice::activeProcessingContext] {
                                if (adapterMgr.getAdapter(e.adapterId) != a) return;
                                dice::ProcessingScope scope(context);
                                cmdRouter.notifyMasters(names.render(e, *a), e.adapterId);
                            })) {
                        cmdRouter.notifyMasters(dice::notice::groupJoined(e, names.group, inviter, names.inviter), e.adapterId);
                    }
                }
                if (runLegacyHook("GroupAdd")) return;
                std::string g = ev.value("group_joined", std::string());
                if (g.empty()) g = i18n.tr(loc, "event.group_joined");
                if (!g.empty()) a->sendGroupMessage(e.groupId, g);
                return;
            }
            // Blacklist-quit: if a blacklisted user joins and the group's level is
            // "member" (any member triggers退群), leave the group. ("admin" level
            // only triggers for owner-level offenders, which a joiner never is.)
            if (diceFlag("leave_black_qq", false) &&
                cmdRouter.isUserBlacklisted(e.userId) &&
                cmdRouter.blacklistQuitLevel(e.platform, e.groupId, e.adapterId) == "member") {
                a->sendGroupMessage(e.groupId, i18n.tr(loc, "event.blacklist_quit"));
                cmdRouter.requestGroupLeave(a, e.groupId, "黑名单成员入群规则", "blacklist_leave", "黑名单用户" + userLabel(e.userId) + "加入了本群");
                DICE_LOG_INFO_M("群管理", "事件： leaving group {} — blacklisted user {} joined", e.groupId, e.userId);
                return;
            }
            // ── 必须加入用户群 —— 挂靠黑名单检查点（入群事件）。
            // 若本群所有成员中无一人在配置的「用户群」里 → 自动退群。
            // 成员缓存异步刷新，故先请求两边刷新、延时后再比对。
            {
                std::string ug = diceStr("user_group");
                bool enforce  = diceFlag("user_group_enforce", false);
                if (enforce && !ug.empty() && e.groupId != ug) {
                    a->refreshMembers(e.groupId);
                    a->refreshMembers(ug);
                    std::string gid2 = e.groupId, ug2 = ug;
                    auto aw = std::weak_ptr<dice::IAdapter>(a);
                    std::string leaveText = cmdRouter.applySelf(lm, i18n.tr(loc, "event.usergroup_leave", {{"group", ug}}));
                    drogon::app().getLoop()->runAfter(8.0, [aw, gid2, ug2, leaveText, &cmdRouter]() {
                        auto ad = aw.lock(); if (!ad || !ad->isConnected()) return;
                        auto ids = [&](const std::string& g) {
                            std::set<std::string> s;
                            try {
                                nlohmann::json ms = ad->getMembers(g);
                                for (auto& m : ms) {
                                    if (!m.is_object() || !m.contains("user_id")) continue;
                                    s.insert(m["user_id"].is_string() ? m["user_id"].get<std::string>()
                                        : m["user_id"].is_number() ? std::to_string(m["user_id"].get<long long>()) : "");
                                }
                            } catch (...) {}
                            return s;
                        };
                        auto gm = ids(gid2), um = ids(ug2);
                        if (gm.empty() || um.empty()) return;   // 缓存未就绪 → 本轮跳过（下次入群再查）
                        for (const auto& id : gm) if (um.count(id)) return;   // 有交集 → 合规
                        if (!leaveText.empty()) ad->sendGroupMessage(gid2, leaveText);
                        cmdRouter.requestGroupLeave(ad, gid2, "必须加入用户群规则", "usergroup_leave", "本群成员与要求加入的用户群" + ug2 + "没有交集");
                        DICE_LOG_INFO_M("群管理", "事件： 群 {} 无成员在用户群 {} → 自动退群", gid2, ug2);
                    });
                }
            }
            // 入群反馈开关。
            if (!diceFlag("listen_group_add", true)) return;
            if (runLegacyHook("GroupWelcome")) return;
            // A member joined → send the group's .welcome text if configured.
            // welcome with delay + cooldown
            std::string welcome = cmdRouter.groupSettingValue(e.platform, e.groupId, "welcome", e.adapterId);
            if (welcome.empty()) return;
            int welcomeDelay = 0;
            try { auto d = cmdRouter.groupSettingValue(e.platform, e.groupId, "welcome_delay", e.adapterId); if (!d.empty()) welcomeDelay = std::stoi(d); } catch (...) {}
            int welcomeCooldown = 0;
            try { auto c = cmdRouter.groupSettingValue(e.platform, e.groupId, "welcome_cooldown", e.adapterId); if (!c.empty()) welcomeCooldown = std::stoi(c); } catch (...) {}
            auto doWelcome = [=](const std::string& uid) {
                std::string w = welcome;
                auto rep = [&](const std::string& tok, const std::string& val) {
                    size_t p; while ((p = w.find(tok)) != std::string::npos) w.replace(p, tok.size(), val);
                };
                rep("{at}", "[CQ:at,qq=" + uid + "]");
                rep("{user}", uid);
                rep("{nick}", resolveUserNick(uid, e.groupId));
                a->sendGroupMessageCQ(e.groupId, w);
            };
{
                // v2: welcome with debounce + cooldown + proper timer cancellation
                static std::mutex wcMtx;
                static std::map<std::string, std::chrono::steady_clock::time_point> lastW;
                static std::map<std::string, std::vector<std::string>> pendU;
                static std::map<std::string, trantor::TimerId> pendT;
                static std::map<std::string, std::shared_ptr<std::atomic<bool>>> pendCancel;
                std::string key = e.platform + ":" + e.groupId;
                auto now = std::chrono::steady_clock::now();
                std::lock_guard<std::mutex> lk(wcMtx);

                // Cancel any previously pending debounce timer
                if (auto cit = pendCancel.find(key); cit != pendCancel.end())
                    cit->second->store(true);
                if (auto tit = pendT.find(key); tit != pendT.end())
                    drogon::app().getLoop()->invalidateTimer(tit->second);

                if (welcomeDelay <= 0) {
                    // No debounce delay: check cooldown then send immediately or schedule
                    double cdRemain = 0;
                    if (welcomeCooldown > 0) {
                        auto it = lastW.find(key);
                        if (it != lastW.end()) {
                            double elapsed = static_cast<double>(std::chrono::duration_cast<std::chrono::seconds>(now - it->second).count());
                            if (elapsed < welcomeCooldown) cdRemain = welcomeCooldown - elapsed;
                        }
                    }
                    if (cdRemain <= 0) {
                        doWelcome(e.userId);
                        lastW[key] = now;
                    } else {
                        // Schedule: send after remaining cooldown
                        auto cancelled = std::make_shared<std::atomic<bool>>(false);
                        pendCancel[key] = cancelled;
                        auto self = a; auto gid = e.groupId; auto plat = e.platform; auto uid = e.userId;
                        pendT[key] = drogon::app().getLoop()->runAfter(cdRemain, [self, gid, plat, uid, key, cancelled, welcome, &cmdRouter]() {
                            if (cancelled->load()) return;
                            std::string w = welcome;
                            { size_t pos; auto rep=[&](const std::string&t,const std::string&v){ while((pos=w.find(t))!=std::string::npos) w.replace(pos,t.size(),v); };
                              rep("{at}","[CQ:at,qq="+uid+"]"); rep("{user}",uid); rep("{nick}",cmdRouter.lookupNick(plat,uid)); }
                            self->sendGroupMessageCQ(gid, w);
                            { std::lock_guard<std::mutex> lk2(wcMtx); lastW[key]=std::chrono::steady_clock::now(); pendT.erase(key); pendCancel.erase(key); }
                        });
                    }
                } else {
                    // Debounce: buffer user, schedule after max(welcomeDelay, remainingCooldown)
                    pendU[key].push_back(e.userId);
                    double delay = static_cast<double>(welcomeDelay);
                    if (welcomeCooldown > 0) {
                        auto it = lastW.find(key);
                        if (it != lastW.end()) {
                            double elapsed = static_cast<double>(std::chrono::duration_cast<std::chrono::seconds>(now - it->second).count());
                            if (elapsed < welcomeCooldown)
                                delay = (std::max)(delay, static_cast<double>(welcomeCooldown - elapsed));
                        }
                    }
                    auto cancelled = std::make_shared<std::atomic<bool>>(false);
                    pendCancel[key] = cancelled;
                    auto users = pendU[key];
                    auto self = a; auto gid = e.groupId; auto plat = e.platform;
                    pendT[key] = drogon::app().getLoop()->runAfter(delay, [self, gid, plat, key, users, cancelled, welcome, &cmdRouter]() {
                        if (cancelled->load()) return;
                        std::string w = welcome;
                        { size_t pos; auto rep=[&](const std::string&t,const std::string&v){ while((pos=w.find(t))!=std::string::npos) w.replace(pos,t.size(),v); };
                          auto uid = users.back();
                          rep("{at}","[CQ:at,qq="+uid+"]"); rep("{user}",uid); rep("{nick}",cmdRouter.lookupNick(plat,uid)); }
                        self->sendGroupMessageCQ(gid, w);
                        { std::lock_guard<std::mutex> lk2(wcMtx); lastW[key]=std::chrono::steady_clock::now(); pendU.erase(key); pendT.erase(key); pendCancel.erase(key); }
                    });
                }
}
        } else if (e.type == ET::kGroupDecrease) {
            runLegacyHook("GroupDecrease"); // observational; cannot suppress leave bookkeeping
            // observed 已把「刚提交的退群请求 + 没有其他操作者的踢出回执」改写成主动退出。
            // 自动拉黑只在开关打开、且仍判定为被踢时执行；主动退群回执不会写入黑名单。
            if (!observed.selfId.empty() && observed.userId == observed.selfId && !observed.groupId.empty()) {
                {
                    std::lock_guard licenseLock(dice::groupPresenceMutex());
                    cmdRouter.setGroupSettingFor(observed.platform, observed.groupId, "left", "1", observed.adapterId);
                    if (!cmdRouter.groupSettingValue(observed.platform, observed.groupId, "licenseRosterCheck", observed.adapterId).empty())
                        cmdRouter.setGroupSettingFor(observed.platform, observed.groupId, "licenseRosterCheck", "", observed.adapterId);
                    if (!cmdRouter.licenseState(eventContext).empty()) cmdRouter.writeLicense(eventContext, "");
                }
                auto intent = dice::notice::LeaveIntents::instance().take(observed.adapterId, observed.platform, observed.groupId);
                if (!intent && observed.extra.is_object()) {
                    const auto native = observed.extra.find("__identity_native_target");
                    if (native != observed.extra.end() && native->is_string()) intent = dice::notice::LeaveIntents::instance().take(observed.adapterId, observed.platform, native->get<std::string>());
                }
                cmdRouter.notifyMasters(dice::notice::groupDeparture(observed, groupNameForNotice(observed.groupId),
                    resolveUserNick(observed.operatorId, observed.groupId), intent), observed.adapterId);
            }
            if (dice::notice::reportedAsKick(observed.subType)) {
                using dice::legacy_punish::KickSubject;
                const bool witness = diceFlag("listen_other_dice_kick", false) && observed.userId != observed.selfId
                    && cmdRouter.isDiceBot(observed.userId);
                const auto subject = dice::legacy_punish::kickSubject(observed, witness);
                const auto flags = dice::legacy_punish::kickFlags(diceSettings, subject);
                const bool handled = subject != KickSubject::None && runLegacyHook("GroupKicked");
                if (flags.any() && !handled) {
                    // 从其他账号目击本机的官骰时，只匹配真实 QQ 号，不能把 AppID 或 OpenID 当作 QQ 号。
                    if (subject == KickSubject::OtherDice && dice::legacy_punish::allowsAutoBlacklist(observed)) {
                        for (const auto& other : adapterMgr.allAdapters()) {
                            auto official = std::dynamic_pointer_cast<dice::QQOfficialAdapter>(other);
                            if (official && official->displayQQ() == observed.userId) {
                                observed.memberIsRobot = true;
                                break;
                            }
                        }
                    }
                    cmdRouter.enforceLegacyKickPunish(observed, subject, flags);
                }
            }
        } else if (e.type == ET::kGroupBan) {
            const bool whole = e.userId == "0" || e.subType == "whole_ban" || e.subType == "whole_lift_ban";
            if (!e.groupId.empty() && (whole || (!e.selfId.empty() && e.userId == e.selfId))) {
                cmdRouter.notifyMasters(dice::notice::groupModeration(e, groupNameForNotice(e.groupId), resolveUserNick(e.operatorId, e.groupId)), e.adapterId);
            }
            const bool mutedSelf = !e.selfId.empty() && e.userId == e.selfId;
            const auto flags = dice::legacy_punish::muteFlags(diceSettings);
            if (dice::legacy_punish::shouldConsiderMute(e, mutedSelf)
                && !runLegacyHook("GroupBanned") && flags.any()) {
                cmdRouter.enforceLegacyMutePunish(e, flags);
            }
        } else if (e.type == ET::kGroupAdmin) {
            if (!e.selfId.empty() && e.userId == e.selfId && !e.groupId.empty()) {
                a->refreshMembers(e.groupId);
                cmdRouter.notifyMasters(dice::notice::groupModeration(e, groupNameForNotice(e.groupId), resolveUserNick(e.operatorId, e.groupId)), e.adapterId);
            }
        } else if (e.type == ET::kPoke) {
            // Poke is a unique event, never an artificial text keyword.
            if (e.selfId.empty() || e.userId != e.selfId) return;
            if (runLegacyHook("Poke")) return;
            auto pm = dice::poke_reply::replyMessage(e);
            pm.senderName = resolveUserNick(e.operatorId, e.groupId);
            const bool pv = e.groupId.empty();
            if (cmdRouter.isGroupDisabled(pm) || !cmdRouter.groupFeatureEnabled(pm, "reply")) return;

            const auto definition = dice::poke_reply::definition(ev, i18n.tr(loc, "event.poke"));
            const auto rule = dice::reply_definition::replyRuleFromJson(definition);
            const auto key = "poke|" + e.adapterId + "|" +
                std::to_string(std::hash<std::string>{}(definition.dump())) + "|";
            dice::ReplyCtx ctx{pm.platform, pv ? "" : pm.targetId, pm.senderId, pm.adapterId};
            const auto pick = replyManager.pickEventReply(rule, ctx, key);
            const auto style = a->effectivePresentationStyle();
            dice::ContentFormat preferred = a->preferredReplyFormat(pm);
            if (cmdRouter.conversationPlainText(pm)) preferred = dice::ContentFormat::kPlainText;
            dice::I18n::beginOutboundCapture(preferred, style);
            std::string reply;
            bool snAcknowledgment = false;
            dice::CommandRouter::ReplyContext pokeContext{pm};
            if (pick.rule) {
                const auto command = definition.value("command", std::string());
                if (!command.empty()) {
                    pm.content = command; pm.rawContent = command; pm.displayContent = command;
                    reply = cmdRouter.handleMessage(pokeContext);
                    snAcknowledgment = cmdRouter.lastReplyIsSnAcknowledgment();
                    if (reply.empty()) {
                        pokeContext.character.reset();
                        std::string source;
                        reply = replyFallback(pm, source);
                    }
                } else {
                    auto text = replyManager.pickResult(*pick.rule);
                    size_t pos = 0;
                    const auto at = "[CQ:at,qq=" + e.operatorId + "]";
                    while ((pos = text.find("{at}", pos)) != std::string::npos) {
                        text.replace(pos, 4, at); pos += at.size();
                    }
                    reply = cmdRouter.renderReply(pm, text, "", dice::MatchType::kKeyword);
                }
            } else if (!pick.notice.empty()) {
                reply = cmdRouter.renderReply(pm, pick.notice, "", dice::MatchType::kKeyword);
            }
            auto format = dice::I18n::endOutboundCapture();
            if (reply.empty()) return;
            reply = cmdRouter.finalizeReply(pm, pokeContext.subject(), std::move(reply), format);
            auto expanded = dice::presentation::expandComponents(reply, style, preferred, pm.platform == "qq_official");
            reply = std::move(expanded.text);
            if (expanded.usedMarkdown) format = dice::ContentFormat::kMarkdown;
            pm.presentationActions = std::move(expanded.actions);
            if (!snAcknowledgment) pm.snBanner = cmdRouter.officialSnBanner(pm);
            if (!pm.snBanner.empty()) {
                pm.snBannerStyle = cmdRouter.officialSnBannerStyle(pm);
                pm.snBannerTemplate = cmdRouter.officialSnBannerTemplate(pm);
                pm.snBannerColor = cmdRouter.officialSnBannerColor(pm);
            }
            a->sendReplyFormatted(pm, reply, format);
            DICE_LOG_INFO_M("群管理", "事件： poked by {} in group {}", e.operatorId, e.groupId);
        } else if (e.type == ET::kFriendAdd) {
            a->refreshGroupList();   // 同步刷新好友列表缓存（非好友邀请判定依赖它）
            if (!diceFlag("listen_friend_add", true)) return;       // 新好友事件开关
            if (runLegacyHook("FriendAdd")) return;
            // B：新好友通过通知骰主。
            cmdRouter.notifyMasters({"friend_add", "新好友已添加",
                "已与" + dice::notice::named(resolveUserNick(e.userId, ""), e.userId) + "成为好友。", 2}, e.adapterId);
            std::string fw = ev.value("friend_welcome", std::string());
            if (fw.empty()) fw = i18n.tr(loc, "event.friend_welcome");
            if (!fw.empty()) a->sendPrivateMessage(e.userId, fw);
            // ── 新好友不在用户群 → 私聊发送用户群邀请（群号+引导文本）。
            // 说明：OneBot v11 无标准「发送群邀请卡片」API，先以私聊文本邀请。
            {
                std::string ug = diceStr("user_group");
                if (!ug.empty() && diceFlag("user_group_invite", true)) {
                    a->refreshMembers(ug);
                    std::string uid2 = e.userId, ug2 = ug;
                    auto aw = std::weak_ptr<dice::IAdapter>(a);
                    std::string inviteText = cmdRouter.applySelf(lm,
                        i18n.tr(loc, "event.usergroup_invite", {{"group", ug}}));
                    drogon::app().getLoop()->runAfter(6.0, [aw, uid2, ug2, inviteText]() {
                        auto ad = aw.lock(); if (!ad || !ad->isConnected()) return;
                        try {
                            nlohmann::json ms = ad->getMembers(ug2);
                            for (auto& m : ms) {
                                if (!m.is_object() || !m.contains("user_id")) continue;
                                std::string mid = m["user_id"].is_string() ? m["user_id"].get<std::string>()
                                    : m["user_id"].is_number() ? std::to_string(m["user_id"].get<long long>()) : "";
                                if (mid == uid2) return;   // 已在用户群 → 不打扰
                            }
                        } catch (...) {}
                        if (!inviteText.empty()) ad->sendPrivateMessage(uid2, inviteText);
                        DICE_LOG_INFO_M("群管理", "事件： 新好友 {} 不在用户群 {} → 已私聊邀请", uid2, ug2);
                    });
                }
            }
        } else if (e.type == ET::kFriendRequest) {
            if (jsMod.friendRequestRejected()) {
                const auto pluginReason = jsMod.lastFriendRequestReason();
                reportRequest("已提交自动拒绝",
                    pluginReason.empty() ? "JS 插件拒绝好友申请" : ("JS 插件拒绝：" + pluginReason));
                DICE_LOG_INFO_M("群管理", "事件： JS 插件拒绝好友申请 from {}", e.userId);
                return;
            }
            if (!diceFlag("listen_friend_request", true)) return;    // 好友请求事件开关
            // 策略：all=任意通过 / keyword=含关键词才通过(其余留人工) /
            //       whitelist=白名单 / group_used=曾在任意群触发指令 /
            //       nonblacklist=非黑名单 / reject=禁止任何人添加 /
            //       manual=不自动处理。未设 friend_policy 时由旧 auto_approve_friend 派生。
            std::string pol = ev.value("friend_policy", std::string());
            if (pol.empty()) pol = ev.value("auto_approve_friend", false)
                ? (ev.value("friend_keyword", std::string()).empty() ? "all" : "keyword") : "manual";
            const bool usedInGroup = pol == "group_used"
                && cmdRouter.hasGroupCommandHistory(e.platform, e.userId);
            const auto decision = dice::evaluateFriendRequest(
                pol, e.comment, ev.value("friend_keyword", std::string()), usedInGroup,
                cmdRouter.isUserWhitelisted(e.userId), cmdRouter.isUserBlacklisted(e.userId));
            if (decision != dice::FriendRequestDecision::kReject
                && legacyRequestVeto(true)) {
                reportRequest(legacyRequestOutcome, legacyRequestReason); return;
            }
            if (decision == dice::FriendRequestDecision::kApprove) {
                a->setFriendRequest(e.flag, true);
                if (pol == "group_used")
                    DICE_LOG_INFO_M("群管理", "事件： 好友申请因存在群聊指令记录自动通过 from {}", e.userId);
                else if (pol == "keyword")
                    DICE_LOG_INFO_M("群管理", "事件： 好友申请含关键词自动通过 from {}", e.userId);
                else
                    DICE_LOG_INFO_M("群管理", "事件： 好友申请自动通过(任意) from {}", e.userId);
            } else if (decision == dice::FriendRequestDecision::kReject) {
                a->setFriendRequest(e.flag, false);
                DICE_LOG_INFO_M("群管理", "事件： 好友申请自动拒绝(禁止添加) from {}", e.userId);
            }   // manual / 条件不满足 → 留人工，不处理
            const bool approve = decision == dice::FriendRequestDecision::kApprove;
            const bool reject = decision == dice::FriendRequestDecision::kReject;
            const auto reason = pol == "all" ? "当前好友策略允许所有申请"
                : pol == "keyword" ? (approve ? "附言命中好友验证关键词" : "附言未命中好友验证关键词，未提交审批")
                : pol == "whitelist" ? (approve ? "申请人在好友白名单中" : "申请人不在好友白名单中，未提交审批")
                : pol == "group_used" ? (approve ? "申请人有群聊指令使用记录" : "未找到申请人的群聊指令使用记录，未提交审批")
                : pol == "nonblacklist" ? (approve ? "申请人不在黑名单中" : "申请人在黑名单中，按当前策略保留人工处理")
                : reject ? "当前好友策略禁止添加" : "当前为人工审批模式，未提交同意或拒绝";
            reportRequest(approve ? "已提交自动同意" : reject ? "已提交自动拒绝" : "等待人工处理", reason);
        } else if (e.type == ET::kGroupRequest) {
            if (jsMod.requestDecisionTaken()) {
                const bool approve = jsMod.lastGroupRequestApproved();
                const auto pluginReason = jsMod.lastGroupRequestReason();
                reportRequest(approve ? "已提交自动同意" : "已提交自动拒绝",
                    pluginReason.empty()
                        ? (approve ? "JS 插件同意入群申请" : "JS 插件拒绝入群申请")
                        : (approve ? "JS 插件同意入群申请" : ("JS 插件拒绝：" + pluginReason)));
                DICE_LOG_INFO_M("群管理", "事件： JS 插件{}群 {} 加群申请 from {}",
                    approve ? "通过" : "拒绝", e.groupId, e.userId);
                return;
            }
            if (!diceFlag("listen_group_request", true)) return;     // 群请求事件开关
            if (e.subType == "invite") {
                // 记录群邀请人。
                // 无论走哪条审批路径（自动/人工）都先记下，邀请人视同群管理（canRoomHost）。
                if (!e.userId.empty() && !e.groupId.empty())
                    cmdRouter.setGroupSettingFor(e.platform, e.groupId, "inviter", e.userId, e.adapterId);
                // 加群邀请（机器人被邀请进群）。注意：邀请事件不含群名称，故「群名含
                // 非法关键词」无法在此判定 → 归入「进群后自动退群」规则（另行规划）。
                // 叠加拒绝：黑名单群邀请永远先拒。
                if (ev.value("group_invite_reject_blacklist", true) && cmdRouter.isGroupBanned(e.groupId)) {
                    a->setGroupRequest(e.flag, e.subType, false, "blacklisted group");
                    reportRequest("已提交自动拒绝", "目标群在黑名单中");
                    DICE_LOG_INFO_M("群管理", "事件： 黑名单群邀请自动拒绝 group {}", e.groupId);
                    return;
                }
                // 叠加拒绝：非好友邀请（广告号常批量拉群成员进其他群）。Master/白名单豁免；
                // 好友列表未同步（空）时放行，避免误杀。
                if (ev.value("group_invite_reject_nonfriend", false)
                    && !cmdRouter.isMasterUser(e.platform, e.userId)
                    && !cmdRouter.isUserWhitelisted(e.userId)) {
                    auto fl = a->getFriendList();
                    bool isFriend = fl.empty();   // 空=未知 → 视同好友放行
                    for (const auto& f : fl) if (f == e.userId) { isFriend = true; break; }
                    if (!isFriend) {
                        a->setGroupRequest(e.flag, e.subType, false, "");
                        DICE_LOG_INFO_M("群管理", "事件： 非好友 {} 的群邀请自动拒绝 group {}", e.userId, e.groupId);
                        reportRequest("已提交自动拒绝", "邀请人不是好友，且开启了拒绝非好友邀请");
                        return;
                    }
                }
                std::string pol = ev.value("group_invite_policy", std::string());
                if (pol.empty()) pol = ev.value("auto_approve_group", false) ? "all" : "manual";
                const bool hostApproves = pol == "all" || (pol == "whitelist"
                    && (cmdRouter.isMasterUser(e.platform, e.userId) || cmdRouter.isUserWhitelisted(e.userId)));
                if (pol != "reject" && legacyRequestVeto(false)) {
                    reportRequest(legacyRequestOutcome, legacyRequestReason); return;
                }
                if (pol == "all") {
                    a->setGroupRequest(e.flag, e.subType, true);
                    DICE_LOG_INFO_M("群管理", "事件： 群邀请自动通过(任意) group {}", e.groupId);
                } else if (pol == "whitelist") {
                    if (cmdRouter.isMasterUser(e.platform, e.userId) || cmdRouter.isUserWhitelisted(e.userId)) {
                        a->setGroupRequest(e.flag, e.subType, true);
                        DICE_LOG_INFO_M("群管理", "事件： 白名单/Master 群邀请自动通过 group {} by {}", e.groupId, e.userId);
                    }   // 非白名单 → 留人工
                } else if (pol == "reject") {
                    a->setGroupRequest(e.flag, e.subType, false, "");
                    DICE_LOG_INFO_M("群管理", "事件： 群邀请自动拒绝 group {}", e.groupId);
                }   // ignore / manual → 不处理（忽视所有邀请）
                reportRequest(hostApproves ? "已提交自动同意" : pol == "reject" ? "已提交自动拒绝" : "等待人工处理",
                    pol == "all" ? "当前群邀请策略允许所有邀请"
                    : pol == "whitelist" ? (hostApproves ? "邀请人为骰主或在白名单中" : "邀请人不是骰主且不在白名单中，未提交审批")
                    : pol == "reject" ? "当前策略禁止接受群邀请" : "当前策略不自动处理邀请，未提交同意或拒绝");
            } else {
                // sub_type=add：有人申请加入机器人作为管理员的群。
                // 优先看本群 .group auto pass 设置（all=全过 / 关键字=验证消息含关键字才过）。
                std::string ap = cmdRouter.groupSettingValue(e.platform, e.groupId, "autoPass", e.adapterId);
                const bool hostApproves = !ap.empty() ? ap == "all" || (!e.comment.empty() && e.comment.find(ap) != std::string::npos)
                    : ev.value("auto_approve_group", false) && (ev.value("group_keyword", std::string()).empty()
                        || e.comment.find(ev.value("group_keyword", std::string())) != std::string::npos);
                if (legacyRequestVeto(false)) { reportRequest(legacyRequestOutcome, legacyRequestReason); return; }
                if (!ap.empty()) {
                    if (ap == "all" || (!e.comment.empty() && e.comment.find(ap) != std::string::npos)) {
                        a->setGroupRequest(e.flag, e.subType, true);
                        DICE_LOG_INFO_M("群管理", "事件： 群 {} 加群申请自动通过(auto pass) from {}", e.groupId, e.userId);
                    }   // 不含关键字 → 留人工
                    reportRequest(hostApproves ? "已提交自动同意" : "等待人工处理",
                        ap == "all" ? "本群 auto pass 允许所有申请" : hostApproves ? "附言命中本群 auto pass 关键词" : "附言未命中本群 auto pass 关键词，未提交审批");
                    return;   // 本群已配 autoPass，以它为准，不再走旧全局行为
                }
                // 无 per-group 设置 → 回退旧全局行为。
                if (!ev.value("auto_approve_group", false)) { reportRequest("等待人工处理", "未开启群成员申请自动审批，未提交同意或拒绝"); return; }
                std::string kw = ev.value("group_keyword", std::string());
                if (!kw.empty() && e.comment.find(kw) == std::string::npos) { reportRequest("等待人工处理", "附言未命中群成员验证关键词，未提交审批"); return; }
                a->setGroupRequest(e.flag, e.subType, true);
                reportRequest("已提交自动同意", kw.empty() ? "已开启群成员申请自动审批" : "附言命中群成员验证关键词");
                DICE_LOG_INFO_M("群管理", "事件： auto-approved group join request for group {}", e.groupId);
            }
        }
    });

    // Register adapters from DB (don't start yet — wait for event loop)
    auto* st = db.getStorage();
    if (st) {
        auto rowFromConfig = [](const nlohmann::json& a) {
            dice::AdapterRow row;
            row.name = dice::utils::trim(a.value("name", std::string()));
            row.type = static_cast<int>(dice::adapterTypeFromString(a.value("type", std::string("onebot_v11"))));
            const std::string mode = a.value("connection_mode", a.value("connectionMode", std::string("forward_ws")));
            row.connectionMode = static_cast<int>(dice::connectionModeFromString(mode));
            row.endpoint = a.value("endpoint", std::string());
            row.accessToken = a.value("access_token", a.value("accessToken", std::string()));
            row.enabled = a.value("enabled", false);
            nlohmann::json extra{
                {"heartApiKey", a.value("heart_api_key", a.value("heartApiKey", std::string()))},
                {"personaSelection", a.value("persona_selection", a.value("personaSelection", std::string("all")))},
                {"selectablePersonaIds", a.value("selectable_persona_ids", a.value("selectablePersonaIds", nlohmann::json::array()))},
                {"defaultPersonaId", a.value("default_persona_id", a.value("defaultPersonaId", 0))},
            };
            if (row.type == static_cast<int>(dice::AdapterType::kMilky)) {
                row.connectionMode = 0;
                extra["eventEndpoint"] = a.value("event_endpoint", a.value("eventEndpoint", std::string()));
            }
            if (row.type == static_cast<int>(dice::AdapterType::kOpenOPQ) && a.contains("openopq") && a["openopq"].is_object()) {
                row.connectionMode = a["openopq"].value("transport", std::string("forward_ws")) == "reverse_ws" ? 1 : 0;
                const auto& opq = a["openopq"];
                extra["openopq"] = {{"account", opq.value("account", std::string())},
                                    {"consolePort", opq.value("console_port", opq.value("consolePort", 0))},
                                    {"transport", opq.value("transport", std::string("forward_ws"))}};
            }
            if (row.type == static_cast<int>(dice::AdapterType::kQQOfficial)) {
                extra["appId"] = a.value("app_id", a.value("appId", std::string()));
                extra["appSecret"] = a.value("app_secret", a.value("appSecret", std::string()));
                extra["qqNumber"] = a.value("qq_number", a.value("qqNumber", std::string()));
                extra["forceVerifyImageResource"] = a.value("force_verify_image_resource", a.value("forceVerifyImageResource", false));
                extra["subscribeGroupMemberEvents"] = a.value("subscribe_group_member_events", a.value("subscribeGroupMemberEvents", false));
                extra["autoAcknowledgeInteractions"] = a.value("auto_acknowledge_interactions", a.value("autoAcknowledgeInteractions", true));
                extra["qqRichReplies"] = dice::qq_rich::style(a.value("qq_rich_replies", a.value("qqRichReplies", std::string("off"))));
                extra["qqInteractions"] = dice::qq_rich::interaction(a.value("qq_interactions", a.value("qqInteractions", std::string("links"))));
                extra["receiveMode"] = dice::qqwebhook::isWebhook(a.value("receive_mode", a.value("receiveMode", a.value("qqReceiveMode", std::string("gateway"))))) ? "webhook" : "gateway";
            }
            row.config = extra.dump();
            return row;
        };
        auto configFromRow = [](const dice::AdapterRow& row) {
            nlohmann::json extra = nlohmann::json::parse(row.config, nullptr, false);
            if (!extra.is_object()) extra = nlohmann::json::object();
            nlohmann::json a{{"id", row.id}, {"name", row.name}, {"type", dice::adapterTypeToString(static_cast<dice::AdapterType>(row.type))},
                             {"connection_mode", row.type == static_cast<int>(dice::AdapterType::kMilky) ? "forward_ws" : row.connectionMode == 1 ? "reverse_ws" : row.connectionMode == 2 ? "http" : "forward_ws"},
                             {"endpoint", row.endpoint}, {"access_token", row.accessToken}, {"enabled", row.enabled},
                             {"heart_api_key", extra.value("heartApiKey", std::string())},
                             {"persona_selection", extra.value("personaSelection", std::string("all"))},
                             {"selectable_persona_ids", extra.value("selectablePersonaIds", nlohmann::json::array())},
                             {"default_persona_id", extra.value("defaultPersonaId", 0)}};
            if (row.type == static_cast<int>(dice::AdapterType::kQQOfficial)) {
                a["app_id"] = extra.value("appId", std::string());
                a["app_secret"] = extra.value("appSecret", std::string());
                a["qq_number"] = extra.value("qqNumber", std::string());
                a["force_verify_image_resource"] = extra.value("forceVerifyImageResource", false);
                a["subscribe_group_member_events"] = extra.value("subscribeGroupMemberEvents", false);
                a["auto_acknowledge_interactions"] = extra.value("autoAcknowledgeInteractions", true);
                a["qq_rich_replies"] = extra.value("qqRichReplies", std::string("off"));
                a["qq_interactions"] = extra.value("qqInteractions", std::string("links"));
                a["receive_mode"] = dice::qqwebhook::isWebhook(extra.value("receiveMode", std::string())) ? "webhook" : "gateway";
            }
            if (row.type == static_cast<int>(dice::AdapterType::kMilky)) {
                a["event_endpoint"] = extra.value("eventEndpoint", extra.value("event_endpoint", std::string()));
            }
            if (row.type == static_cast<int>(dice::AdapterType::kOpenOPQ) && extra.contains("openopq") && extra["openopq"].is_object()) {
                const auto& opq = extra["openopq"];
                a["openopq"] = {{"account", opq.value("account", std::string())},
                                {"console_port", opq.value("consolePort", 0)},
                                {"transport", opq.value("transport", std::string("forward_ws"))}};
            }
            return a;
        };
        if (adaptersNeedExport) {
            nlohmann::json exported = nlohmann::json::array();
            for (const auto& row : st->get_all<dice::AdapterRow>()) exported.push_back(configFromRow(row));
            configMgr.set<nlohmann::json>("adapters", exported);
            configMgr.save();
            DICE_LOG_INFO("Exported {} database adapter(s) into adapters.json", exported.size());
        } else {
            const nlohmann::json cfgAll = configMgr.getAll();
            std::unordered_set<int> configuredIds;
            std::unordered_map<int, dice::AdapterRow> existing;
            for (const auto& row : st->get_all<dice::AdapterRow>()) existing.emplace(row.id, row);
            nlohmann::json normalized = nlohmann::json::array();
            if (cfgAll.contains("adapters") && cfgAll["adapters"].is_array()) {
                for (const auto& a : cfgAll["adapters"]) {
                    if (!a.is_object()) continue;
                    dice::AdapterRow row = rowFromConfig(a);
                    int configuredId = 0;
                    try {
                        if (a.contains("id") && a["id"].is_number_integer()) configuredId = a["id"].get<int>();
                        else if (a.contains("id") && a["id"].is_string()) configuredId = std::stoi(a["id"].get<std::string>());
                    } catch (...) { configuredId = 0; }
                    if (configuredId > 0 && existing.count(configuredId)) {
                        row.id = configuredId;
                        st->update(row);
                    } else {
                        row.id = st->insert(row);
                    }
                    configuredIds.insert(row.id);
                    normalized.push_back(configFromRow(row));
                }
            }
            for (const auto& [id, row] : existing) if (!configuredIds.count(id)) st->remove<dice::AdapterRow>(id);
            // New entries and old UUID-style IDs become concrete, stable IDs.
            configMgr.set<nlohmann::json>("adapters", normalized);
            configMgr.save();
            DICE_LOG_INFO("Loaded {} adapter(s) from adapters.json", normalized.size());
        }

        // Older builds stored one Heart key globally. It can be migrated without
        // ambiguity only when exactly one enabled adapter exists.
        const std::string legacyHeartKey = configMgr.get<std::string>("dice/heart_token", std::string());
        if (!legacyHeartKey.empty()) {
            auto rows = st->get_all<dice::AdapterRow>();
            std::vector<dice::AdapterRow*> enabledRows;
            for (auto& row : rows) if (row.enabled) enabledRows.push_back(&row);
            if (enabledRows.size() == 1) {
                auto& row = *enabledRows.front();
                nlohmann::json extra = nlohmann::json::parse(row.config, nullptr, false);
                if (!extra.is_object()) extra = nlohmann::json::object();
                if (extra.value("heartApiKey", std::string()).empty()) {
                    extra["heartApiKey"] = legacyHeartKey;
                    row.config = extra.dump();
                    st->update(row);
                    configMgr.set<std::string>("dice/heart_token", std::string());
                    nlohmann::json exported = nlohmann::json::array();
                    for (const auto& item : st->get_all<dice::AdapterRow>()) exported.push_back(configFromRow(item));
                    configMgr.set<nlohmann::json>("adapters", exported);
                    configMgr.save();
                    DICE_LOG_INFO("Migrated legacy global Heart API Key to adapter '{}'", row.name);
                }
            } else {
                DICE_LOG_WARN("Global Heart API Key cannot be migrated automatically: configure a Key on each adapter");
            }
        }

        auto adapters = st->get_all<dice::AdapterRow>();
        bool migratedAdapterRuntimeSettings = false;
        for (auto& row : adapters) {
            nlohmann::json extra = nlohmann::json::parse(row.config, nullptr, false);
            if (!extra.is_object()) extra = nlohmann::json::object();
            if (extra.contains("message_format")) {
                const std::string mode = extra.value("message_format", std::string());
                if (mode == "traditional" || mode == "card" || mode == "standard" || mode == "visual") {
                    dice::scoped_settings::setSection(configMgr, "account",
                        std::to_string(row.id), "dice",
                        nlohmann::json{{"message_format", mode}});
                }
                extra.erase("message_format");
                row.config = extra.dump();
                st->update(row);
                migratedAdapterRuntimeSettings = true;
            }
            if (row.enabled) {
                // 与 WebUI 增改共用同一工厂（api_service::makeRuntimeAdapter），
                // 避免此处漏掉新平台——曾把 Discord/KOOK 行当 OneBot 建导致空端点重连死循环。
                auto adapter = dice::api::makeRuntimeAdapter(row);
                dice::api::applyScopedAdapterSettings(adapter, configMgr);
                adapterMgr.registerAdapter(adapter);
            }
        }
        if (migratedAdapterRuntimeSettings) {
            nlohmann::json exported = nlohmann::json::array();
            for (const auto& row : st->get_all<dice::AdapterRow>()) exported.push_back(configFromRow(row));
            configMgr.set<nlohmann::json>("adapters", exported);
            configMgr.save();
        }
    }

    DICE_LOG_SUCCESS_M("适配器", "适配器管理已初始化，准备连接已启用的账号。");

    // 运行报错推送：挂接 spdlog 错误 sink，
    // ERROR 级日志推送给订阅了「错误」级别的骰主通知窗口（60s 节流 + 防递归）。
    // Defer delivery: the logging thread may currently own config/plugin locks.
    // A weak lifetime prevents queued/global-sink callbacks using dead services
    // after realMain unwinds on startup failure or normal shutdown.
    auto errorNotificationLifetime = std::make_shared<int>(0);
    dice::getLogger()->sinks().push_back(std::make_shared<dice::notice::ErrorNotifySink>(
        [lifetime = std::weak_ptr<int>(errorNotificationLifetime), &configMgr, &adapterMgr](const dice::notice::ErrorReport& report) {
            if (lifetime.expired()) return;
            drogon::app().getLoop()->queueInLoop([lifetime, &configMgr, &adapterMgr, report] {
                if (lifetime.expired()) return;
                try {
                    dice::ProcessingScope errorScope(report.processing);
                    dice::notice::notify(configMgr, adapterMgr, dice::notice::kError,
                        report.body(), report.processing.origin.platform, report.processing.origin.groupId,
                        "error", report.processing.origin.adapterId);
                } catch (...) {
                    // notify() may fail before reaching a transport (for
                    // example, while reading configuration). Its own scope
                    // has already unwound; don't turn this into another notice.
                    dice::ProcessingScope failedNotice(dice::ProcessingSource{"通知", "运行错误通知", "", ""});
                    DICE_LOG_EXCEPTION("发送运行错误通知失败");
                }
            });
        }));

    // ── 9. Start drogon HTTP server ──────────────────────────
    int port = configMgr.get<int>("server/port", 18088);
    std::string host = configMgr.get<std::string>("server/host", "0.0.0.0");

    DICE_LOG_INFO_M("管理面板", "正在启动管理面板，监听地址 {}，端口 {}。", host, port);
#ifdef __ANDROID__
    // WebView still opens 127.0.0.1 (passwordless). LAN peers on 0.0.0.0 need a panel password.
    if (host == "0.0.0.0" || host == "::")
        DICE_LOG_INFO_M("管理面板", "局域网可用 http://<手机IP>:{} ；本机页面免密，其它设备需密码。", port);
#endif

    auto& app = drogon::app();
    dice::image_resources::registerRoutes(imageResources);
    dice::image_resources::registerDeckPackageRoutes(imageResources, [&cardDeck] { cardDeck.reload({"decks", "data/decks"}); },
        [&cardDeck, imageResources](const std::string& entry) -> std::optional<std::filesystem::path> {
            const auto source = cardDeck.getSourceInfo(entry);
            if (!source || !dice::deck_files::isSafeJsonFilename(source->filename)) return std::nullopt;
            const auto work = imageResources->dataRoot().parent_path();
            auto file = (source->bundled ? work / "decks" : imageResources->dataRoot() / "decks") / u8path(source->filename);
            if (!std::filesystem::exists(file) && source->bundled) file = work.parent_path() / "decks" / u8path(source->filename);
            if (!dice::migration_resources::safePath(work, file) && !dice::migration_resources::safePath(work.parent_path() / "decks", file)) throw std::runtime_error("依赖牌堆路径不安全");
            return file;
        });
    app.setLogLevel(trantor::Logger::kWarn);
    dice::installHttpDiagnostics(app);
    app.addListener(host, static_cast<uint16_t>(port));
    // Android 壳与桌面 App 都从工作目录的 .panel-url 读实际端口（端口被占用时会顺延）。
#ifdef __ANDROID__
    const bool writePanelUrl = true;
#else
    const bool writePanelUrl = dice::app_host::managed();
#endif
    if (writePanelUrl) {
        std::ofstream panelUrl(".panel-url", std::ios::trunc);
        panelUrl << "http://127.0.0.1:" << port << "/\n";
    }
    app.setThreadNum(4);
    // 上传体积上限：规则包(含 lua/js mod)、牌堆、图片都走 base64 塞进 JSON body，
    // drogon 默认 client_max_body_size 仅 1MB，稍大的规则包就会被拒（报 "string too long"）。
    // 放宽到 128MB，并让大 body 直接驻内存（getBody() 可直接读，不落临时文件）。
    app.setClientMaxBodySize(128 * 1024 * 1024);
    app.setClientMaxMemoryBodySize(128 * 1024 * 1024);

    // 公寓托管实例自动启用第三方登录的后台任务。声明在 configMgr 之后：退出时先于它停止并结束。
    dice::sso::BackgroundTask managedSsoSetup;

    // ── WebUI 登录鉴权与外部访问开关 ─────────────────────
    auto& webAuth = dice::WebAuth::instance();
    webAuth.configure(configMgr.get<std::string>("webui/password", ""),
        std::filesystem::path(configPath) / "webui_sessions.json",
        configMgr.get<std::string>("server/api_key", ""));
#ifdef __ANDROID__
    constexpr bool kDefaultLocalSetupOnly = true;
#else
    constexpr bool kDefaultLocalSetupOnly = false;
#endif
    dice::webui::ExternalPanelAccess::instance().configure(
        configMgr.get<bool>("webui/allow_external", true),
        configMgr.get<bool>("webui/local_setup_only", kDefaultLocalSetupOnly));
    const std::string sessionCookieName = webAuth.sessionCookieName();
    // H2: X-API-Key 凭据（服务间/脚本调用）。仅配置了 key 时生效。
    const std::string apiKey = configMgr.get<std::string>("server/api_key", "");
    const bool diceFlatsManaged = isDiceFlatsManagedMode();

    // 外部 WebUI 访问控制：先于静态文件与动态路由生效，关闭时拒绝非回环面板网页与管理 API，
    // 但放行机器人协议（QQ 官方 Webhook、MCP）和公开媒体资源链接。
    app.registerPreRoutingAdvice(
        [](const drogon::HttpRequestPtr& req,
           drogon::AdviceCallback&& stop, drogon::AdviceChainCallback&& next) {
            const std::string path = dice::authRoutePath(req->path());
            auto& access = dice::webui::ExternalPanelAccess::instance();
            const auto decision = dice::webui::evaluateExternalAccess({
                access.allowExternal(),
                access.localSetupOnly(),
                dice::WebAuth::instance().hasPassword(),
                isLoopbackPeer(req),
                path,
            });
            if (decision == dice::webui::ExternalDecision::Allow) {
                next();
                return;
            }
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setStatusCode(drogon::k403Forbidden);
            resp->addHeader("Cache-Control", "no-store");
            if (path.rfind("/api/", 0) == 0) {
                resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
                if (decision == dice::webui::ExternalDecision::DenySetupLocalOnly) {
                    resp->setBody("{\"code\":403,\"message\":\"setup_local_only\",\"need_setup\":true}");
                } else {
                    resp->setBody("{\"code\":403,\"message\":\"external_webui_disabled\"}");
                }
            } else {
                resp->setContentTypeString("text/html; charset=utf-8");
                resp->setBody(decision == dice::webui::ExternalDecision::DenySetupLocalOnly
                    ? dice::webui::setupLocalOnlyHtmlPage()
                    : dice::webui::disabledHtmlPage());
            }
            stop(resp);
        });

    // 前置拦截：设了口令时，/api/* 需有效会话 Cookie（放行登录/状态查询与静态文件）。
    app.registerPreHandlingAdvice(
        [apiKey, diceFlatsManaged, sessionCookieName, &configMgr, &cmdRouter](const drogon::HttpRequestPtr& req,
           drogon::AdviceCallback&& stop, drogon::AdviceChainCallback&& next) {
            const std::string path = dice::authRoutePath(req->path());
            if (path.rfind("/api/", 0) != 0 ||                       // 静态文件
                path == "/api/auth/login" || path == "/api/auth/status" ||
                path == "/api/auth/logout" || path == "/api/auth/setup" ||
                // 第三方登录：登录页列表、发起授权、回调与图标无需会话。
                path == "/api/auth/sso/providers" || path == "/api/auth/sso/start" ||
                path == "/api/auth/sso/callback" || path == "/api/auth/sso/app/exchange" ||
                path.rfind("/api/auth/sso/logo/", 0) == 0) { next(); return; }
            // BDC daemon obtains this instance's generated API key only from inside
            // the managed container. Host/remote requests never see this bypass.
            if (diceFlatsManaged && path == "/api/managed/bootstrap" &&
                req->method() == drogon::Post && isLoopbackPeer(req)) { next(); return; }
            if (localAppSession(req)) {
                req->attributes()->insert("dn_api_authenticated", true);
                req->attributes()->insert("dn_auth_type", std::string("local_app"));
                req->attributes()->insert("dn_role", std::string("full"));
                req->attributes()->insert("dn_trust", dice::sso::kTrustMaster);
                next(); return;
            }
            auto& auth = dice::WebAuth::instance();
            // 服务间调用不依赖 WebUI 是否已设置口令；否则全新实例虽然已经有
            // server/api_key，却会先被 need_setup 分支挡住，API Key 实际不可用。
            if (!apiKey.empty() && auth.checkApiKey(req->getHeader("X-API-Key"))) {
                req->attributes()->insert("dn_api_authenticated", true);
                req->attributes()->insert("dn_auth_type", std::string("api_key")); next(); return;
            }
            // 未设置口令：浏览器访问仍强制先设置（默认 0.0.0.0 监听，空口令直通 = 未授权接管/RCE）。
            if (!auth.hasPassword()) {
                auto resp = drogon::HttpResponse::newHttpResponse();
                resp->setStatusCode(drogon::k401Unauthorized);
                resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
                resp->setBody("{\"code\":401,\"message\":\"need_setup\",\"need_setup\":true}");
                stop(resp); return;
            }
            std::string sessionToken;
            if (findValidWebSession(auth, req, sessionCookieName, &sessionToken)) {
                // 第三方登录的会话每次按当前配置与本地信任等级重新判定权限。
                int trust = dice::sso::kTrustMaster;
                const auto role = dice::sso::roleOf(auth.identityOf(sessionToken), configMgr, cmdRouter, &trust);
                if (role != dice::sso::Role::None) {
                    if (role == dice::sso::Role::Admin &&
                        dice::sso::blockedForRestrictedAdmin(req->methodString(), path)) {
                        auto resp = drogon::HttpResponse::newHttpResponse();
                        resp->setStatusCode(drogon::k403Forbidden);
                        resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
                        resp->setBody("{\"code\":403,\"message\":\"restricted\"}");
                        stop(resp); return;
                    }
                    req->attributes()->insert("dn_role", std::string(dice::sso::roleName(role)));
                    req->attributes()->insert("dn_api_authenticated", true);
                    req->attributes()->insert("dn_auth_type", std::string("session"));
                    req->attributes()->insert("dn_trust", trust);
                    req->attributes()->insert("dn_qq", auth.identityOf(sessionToken).value("qq", std::string()));
                    next(); return;
                }
                auth.revoke(sessionToken);
            }

            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setStatusCode(drogon::k401Unauthorized);
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody("{\"code\":401,\"message\":\"unauthorized\"}");
            stop(resp);
        });
    {
        auto jResp = [](const nlohmann::json& out, drogon::HttpStatusCode code = drogon::k200OK) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setStatusCode(code);
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody(out.dump());
            return resp;
        };
        // BDC 托管引导：仅 MODE=diceflats 且请求来自容器自身回环地址时开放。
        // 返回值只供 daemon 换取后续正式 X-API-Key 调用，不接受代理头或宿主地址。
        app.registerHandler("/api/managed/bootstrap",
            [jResp, apiKey, diceFlatsManaged](const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                if (!diceFlatsManaged) {
                    cb(jResp({{"code", 404}, {"message", "not_found"}}, drogon::k404NotFound));
                    return;
                }
                if (!isLoopbackPeer(req)) {
                    cb(jResp({{"code", 403}, {"message", "loopback_only"}}, drogon::k403Forbidden));
                    return;
                }
                cb(jResp({{"code", 0}, {"message", "ok"},
                          {"data", {{"api_key", apiKey}, {"mode", "diceflats"}}}}));
            }, {drogon::Post});

        // 是否需要登录 + 当前会话是否已登录。
        app.registerHandler("/api/auth/status",
            [jResp, sessionCookieName, &configMgr, &cmdRouter](const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                auto& auth = dice::WebAuth::instance();
                const bool passwordless = localAppSession(req);
                const bool hasPassword = auth.hasPassword();
                const auto& extAccess = dice::webui::ExternalPanelAccess::instance();
                const bool externalSetupBlocked =
                    !isLoopbackPeer(req) && extAccess.localSetupOnly() && !hasPassword;
                const bool required = !passwordless && hasPassword;
                const bool needSetup = !passwordless && !hasPassword &&
                    allowFirstPasswordSetup(req) && !externalSetupBlocked;
                const bool setupOnDevice = !passwordless && !hasPassword &&
                    (!allowFirstPasswordSetup(req) || externalSetupBlocked);
                std::string token;
                bool usedLegacyCookie = false;
                bool authed = passwordless || (required && findValidWebSession(
                    auth, req, sessionCookieName, &token, &usedLegacyCookie));
                const auto identity = authed && !passwordless ? auth.identityOf(token) : nlohmann::json::object();
                const auto role = passwordless ? dice::sso::Role::Full
                    : authed ? dice::sso::roleOf(identity, configMgr, cmdRouter) : dice::sso::Role::None;
                if (authed && !passwordless && role == dice::sso::Role::None) { auth.revoke(token); authed = false; }
                auto resp = jResp({{"code", 0}, {"message", "ok"},
                    {"data", {{"required", required}, {"authed", authed},
                              {"need_setup", needSetup},
                              {"setup_on_device", setupOnDevice},
                              {"has_password", hasPassword},
                              {"nonstandard_password", dice::WebAuth::nonstandardPassword(
                                  configMgr.get<std::string>("webui/password", ""),
                                  configMgr.get<std::string>("webui/password_checked", ""))},
                              {"allow_external", extAccess.allowExternal()},
                              {"external_setup_blocked", externalSetupBlocked},
                              {"passwordless", passwordless},
                              {"role", authed ? dice::sso::roleName(role) : "none"},
                              {"identity", authed && !identity.empty()
                                  ? nlohmann::json{{"kind", identity.value("kind", std::string())},
                                                   {"provider", identity.value("provider", std::string("bdc"))},
                                                   {"label", identity.value("label", std::string())}}
                                  : nlohmann::json(nullptr)},
                              {"sso", required ? dice::sso::detail::loginProviders(configMgr) : nlohmann::json::array()},
                              {"sso_app", true}}}});
                if (authed && usedLegacyCookie) {
                    // Preserve the remaining 30-day lifetime when migrating a
                    // trusted cookie; memory-only sessions stay session cookies.
                    resp->addCookie(makeWebSessionCookie(
                        sessionCookieName, token,
                        auth.persistentSecondsRemaining(token)));
                }
                cb(resp);
            }, {drogon::Get});
        // 登录：校验口令 → 颁发 token，写 Cookie。
        app.registerHandler("/api/auth/login",
            [jResp, &configMgr, sessionCookieName](const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                try {
                    // M1: 登录限速（同一 IP 60 秒内最多 5 次失败）。
                    static std::mutex sLoginMu;
                    static std::unordered_map<std::string, std::pair<int, long long>> sLoginFails;
                    const std::string ip = req->peerAddr().toIp();
                    {
                        std::lock_guard<std::mutex> lk(sLoginMu);
                        const long long now = static_cast<long long>(std::time(nullptr));
                        auto& f = sLoginFails[ip];
                        if (now - f.second >= 60) f = {0, now};
                        if (f.first >= 5) {
                            cb(jResp({{"code", 429}, {"message", "尝试过于频繁，请稍后再试"}}, drogon::k429TooManyRequests));
                            return;
                        }
                    }
                    auto j = nlohmann::json::parse(req->getBody());
                        std::string pw = j.value("password", "");
                        if (!dice::WebAuth::instance().hasPassword()) {
                            cb(jResp({{"code", 401}, {"message", "请先设置管理密码"}}, drogon::k401Unauthorized));
                            return;
                        }
                        if (dice::WebAuth::instance().checkPassword(pw)) {
                            { std::lock_guard<std::mutex> lk(sLoginMu); sLoginFails.erase(ip); }
                            const bool standard = dice::WebAuth::isValidNewPassword(pw);
                            const std::string newPassword = j.value("new_password", std::string());
                            if (!standard || !newPassword.empty()) {
                                if (!dice::WebAuth::isValidNewPassword(newPassword)) {
                                    if (standard) {
                                        cb(jResp({{"code", 400}, {"message", "密码须为 8-64 位，且必须包含大写字母、小写字母、数字和半角特殊符号"}}, drogon::k400BadRequest));
                                        return;
                                    }
                                    cb(jResp({{"code", 409}, {"message", "旧密码不符合当前安全规则，必须修改"},
                                              {"data", {{"must_change_password", true}}}},
                                             drogon::k409Conflict));
                                    return;
                                }
                                const std::string previousStoredPassword =
                                    configMgr.get<std::string>("webui/password", "");
                                storePanelPassword(configMgr, newPassword);
                                if (!configMgr.save()) {
                                    configMgr.set<std::string>("webui/password", previousStoredPassword);
                                    cb(jResp({{"code", 1}, {"message", "无法保存新密码，请检查 config 目录写入权限"}},
                                             drogon::k500InternalServerError));
                                    return;
                                }
                                dice::WebAuth::instance().setPassword(newPassword);
                            } else if (const auto stored = configMgr.get<std::string>("webui/password", "");
                                       std::string_view(dice::WebAuth::nonstandardPassword(stored,
                                           configMgr.get<std::string>("webui/password_checked", ""))) == "unknown") {
                                // 只存了哈希时看不出原文；这次登录证明它合规，登录页不必再提供更换入口。
                                configMgr.set<std::string>("webui/password_checked", dice::WebAuth::checkedMark(stored));
                                configMgr.save();
                            }
                            // Rotate any current-instance token presented by this
                            // browser, including the legacy cookie during upgrade.
                            revokeRequestWebSessions(
                                dice::WebAuth::instance(), req, sessionCookieName);
                            const bool trustDevice = j.value("trust_device", false);
                            bool trustedPersisted = true;
                            std::string token = dice::WebAuth::instance().issueToken(trustDevice, &trustedPersisted);
                            if (!trustedPersisted) {
                                cb(jResp({{"code", 1}, {"message", "无法保存可信设备会话，请检查 config 目录的写入权限"}}, drogon::k500InternalServerError));
                                return;
                            }
                            auto resp = jResp({{"code", 0}, {"message", "ok"}, {"data", {{"authed", true}}}});
                        // Explicitly persist trusted login across browser and
                        // program restarts. The per-installation cookie name
                        // prevents another localhost port from replacing it.
                        resp->addCookie(makeWebSessionCookie(
                            sessionCookieName, token,
                            trustDevice ? 30 * 24 * 3600 : 0));
                        cb(resp);
                    } else {
                        { std::lock_guard<std::mutex> lk(sLoginMu); const long long now = static_cast<long long>(std::time(nullptr)); auto& f = sLoginFails[ip]; if (now - f.second >= 60) f = {0, now}; ++f.first; }
                        cb(jResp({{"code", 401}, {"message", "密码错误"}}, drogon::k401Unauthorized));
                    }
                } catch (const std::exception& e) { cb(jResp({{"code", 1}, {"message", e.what()}})); }
            }, {drogon::Post});
        dice::sso::registerRoutes(app, configMgr, cmdRouter, configPath, sessionCookieName, makeSsoCookie);
        // 受限管理员收到的 JSON 一律遮住密钥（适配器 Token、AI Key、邮件口令等），新增接口同样生效。
        app.registerPostHandlingAdvice([](const drogon::HttpRequestPtr& req, const drogon::HttpResponsePtr& resp) {
            std::string role;
            try { role = req->attributes()->get<std::string>("dn_role"); } catch (...) { return; }
            if (role != "admin" || !resp) return;
            bool refused = false;
            auto body = dice::sso::restrictedResponseBody(resp->contentTypeString(), std::string(resp->body()), &refused);
            if (!body) return;
            if (refused) {
                resp->setStatusCode(drogon::k403Forbidden);
                resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            }
            resp->setBody(std::move(*body));
        });
        // 公寓托管实例：以公开访问地址自动启用骰子之间账号登录（稍后执行，不拖慢启动）。
        if (const char* publicUrl = std::getenv("DICENEXT_PUBLIC_URL"); diceFlatsManaged && publicUrl && *publicUrl) {
            managedSsoSetup.start([&configMgr, url = std::string(publicUrl)](dice::sso::BackgroundTask& task) {
                if (!task.waitFor(std::chrono::seconds(15))) return;   // 进程正在退出
                try { DICE_LOG_INFO("网页后台：骰子之间账号登录 {}", dice::sso::ensureManagedBdcLogin(configMgr, url)); }
                catch (...) { DICE_LOG_EXCEPTION("managed BDC sign-in setup"); }
            });
        }
        // 首次设置管理口令（仅空口令时可用；成功后自动登录）。
        app.registerHandler("/api/auth/setup",
            [jResp, &configMgr, sessionCookieName](const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                try {
                    if (!allowFirstPasswordSetup(req) ||
                        (dice::webui::ExternalPanelAccess::instance().localSetupOnly() &&
                         !isLoopbackPeer(req))) {
                        cb(jResp({{"code", 403}, {"message", "请先在手机本机的 Dice!Next 中设置管理密码"}}, drogon::k403Forbidden));
                        return;
                    }
                    if (dice::WebAuth::instance().hasPassword()) {
                        cb(jResp({{"code", 403}, {"message", "密码已设置"}}, drogon::k403Forbidden));
                        return;
                    }
                    auto j = nlohmann::json::parse(req->getBody());
                    std::string pw = j.value("password", "");
                    if (!dice::WebAuth::isValidNewPassword(pw)) { cb(jResp({{"code", 400}, {"message", "密码须为 8-64 位，且必须包含大写字母、小写字母、数字和半角特殊符号"}}, drogon::k400BadRequest)); return; }
                    storePanelPassword(configMgr, pw);
                    configMgr.save();
                    dice::WebAuth::instance().setPassword(pw);
                    const bool trustDevice = j.value("trust_device", false);
                    bool trustedPersisted = true;
                    const std::string token = dice::WebAuth::instance().issueToken(trustDevice, &trustedPersisted);
                    if (!trustedPersisted) {
                        cb(jResp({{"code", 1}, {"message", "无法保存可信设备会话，请检查 config 目录的写入权限"}}, drogon::k500InternalServerError));
                        return;
                    }
                    auto resp = jResp({{"code", 0}, {"message", "ok"}, {"data", {{"authed", true}}}});
                    resp->addCookie(makeWebSessionCookie(
                        sessionCookieName, token,
                        trustDevice ? 30 * 24 * 3600 : 0));
                    cb(resp);
                } catch (const std::exception& e) { cb(jResp({{"code", 1}, {"message", e.what()}})); }
            }, {drogon::Post});

        // 退出：吊销当前 token。
        app.registerHandler("/api/auth/logout",
            [jResp, sessionCookieName](const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                revokeRequestWebSessions(
                    dice::WebAuth::instance(), req, sessionCookieName);
                auto resp = jResp({{"code", 0}, {"message", "ok"}});
                resp->addCookie(makeExpiredWebSessionCookie(sessionCookieName));
                cb(resp);
            }, {drogon::Post});
        // 设置/修改/清除 WebUI 口令（已登录态下才可达——前置拦截已保证）。空=关闭鉴权。
        app.registerHandler("/api/system/webui-auth",
            [jResp, &configMgr](const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                try {
                    if (req->method() == drogon::Put) {
                        auto j = nlohmann::json::parse(req->getBody());
                        std::string pw = j.value("password", "");
                        if (!dice::WebAuth::isValidNewPassword(pw, true)) {
                            cb(jResp({{"code", 400}, {"message", "密码须为空，或为 8-64 位且包含大写字母、小写字母、数字和半角特殊符号"}}, drogon::k400BadRequest));
                            return;
                        }
                        storePanelPassword(configMgr, pw);
                        configMgr.save();
                        dice::WebAuth::instance().setPassword(pw);
                    }
                    cb(jResp({{"code", 0}, {"message", "ok"},
                              {"data", {{"enabled", dice::WebAuth::instance().hasPassword()}}}}));
                } catch (const std::exception& e) { cb(jResp({{"code", 1}, {"message", e.what()}})); }
            }, {drogon::Get, drogon::Put});
        // 运行 IP/端口与外部 WebUI 访问开关：
        // - host/port 改动需重启生效（restart_required=true）
        // - allow_external 改动立即生效（关闭时即刻拒绝外部访问并断开已有外部实时连接），并持久化到配置
        app.registerHandler("/api/system/server-config",
            [jResp, &configMgr](const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                try {
                    bool listenChanged = false;
                    bool configChanged = false;
                    if (req->method() == drogon::Put) {
                        auto j = nlohmann::json::parse(req->getBody());
                        if (j.contains("host") && j["host"].is_string()) {
                            const std::string nextHost = j["host"].get<std::string>();
                            if (nextHost != configMgr.get<std::string>("server/host", "0.0.0.0")) {
                                configMgr.set<std::string>("server/host", nextHost);
                                listenChanged = true;
                                configChanged = true;
                            }
                        }
                        if (j.contains("port") && j["port"].is_number()) {
                            int p = j["port"].get<int>();
                            if (p >= 1 && p <= 65535 && p != configMgr.get<int>("server/port", 18088)) {
                                configMgr.set<int>("server/port", p);
                                listenChanged = true;
                                configChanged = true;
                            }
                        }
                        std::optional<bool> nextAllowExternal;
                        if (j.contains("allow_external") && j["allow_external"].is_boolean()) {
                            nextAllowExternal = j["allow_external"].get<bool>();
                            configMgr.set<bool>("webui/allow_external", *nextAllowExternal);
                            configChanged = true;
                        }
                        if (configChanged) {
                            if (!configMgr.save()) {
                                cb(jResp({{"code", 1}, {"message", "无法保存配置，请检查 config 目录写入权限"}}, drogon::k500InternalServerError));
                                return;
                            }
                            if (nextAllowExternal.has_value()) {
                                dice::webui::ExternalPanelAccess::instance().setAllowExternal(*nextAllowExternal);
                            }
                        }
                    }
                    const std::string currentHost = configMgr.get<std::string>("server/host", "0.0.0.0");
                    const bool allowExternal = dice::webui::ExternalPanelAccess::instance().allowExternal();
                    cb(jResp({{"code", 0}, {"message", "ok"}, {"data", {
                        {"host", currentHost},
                        {"port", configMgr.get<int>("server/port", 18088)},
                        {"allow_external", allowExternal},
                        {"loopback_only", dice::webui::isLoopbackHost(currentHost)},
                        {"has_password", dice::WebAuth::instance().hasPassword()},
                        {"restart_required", listenChanged}}}}));
                } catch (const std::exception& e) { cb(jResp({{"code", 1}, {"message", e.what()}})); }
            }, {drogon::Get, drogon::Put});
        // 专用「允许外部 WebUI」开关接口（与 /api/system/server-config 共享同一持久化键与即时生效机制）。
        app.registerHandler("/api/system/external-webui",
            [jResp, &configMgr](const drogon::HttpRequestPtr& req,
                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                try {
                    if (req->method() == drogon::Put) {
                        auto j = nlohmann::json::parse(req->getBody());
                        if (!j.contains("allow_external") || !j["allow_external"].is_boolean()) {
                            cb(jResp({{"code", 400}, {"message", "缺少布尔字段 allow_external"}}, drogon::k400BadRequest));
                            return;
                        }
                        const bool allow = j["allow_external"].get<bool>();
                        configMgr.set<bool>("webui/allow_external", allow);
                        if (!configMgr.save()) {
                            cb(jResp({{"code", 1}, {"message", "无法保存配置，请检查 config 目录写入权限"}}, drogon::k500InternalServerError));
                            return;
                        }
                        dice::webui::ExternalPanelAccess::instance().setAllowExternal(allow);
                    }
                    const std::string currentHost = configMgr.get<std::string>("server/host", "0.0.0.0");
                    cb(jResp({{"code", 0}, {"message", "ok"}, {"data", {
                        {"allow_external", dice::webui::ExternalPanelAccess::instance().allowExternal()},
                        {"loopback_only", dice::webui::isLoopbackHost(currentHost)},
                        {"host", currentHost},
                        {"port", configMgr.get<int>("server/port", 18088)},
                        {"has_password", dice::WebAuth::instance().hasPassword()},
                        {"restart_required", false}}}}));
                } catch (const std::exception& e) { cb(jResp({{"code", 1}, {"message", e.what()}})); }
            }, {drogon::Get, drogon::Put});
    }

    // Static file serving — serve web/dist/ as document root
    namespace fs = std::filesystem;
    auto hasFrontend = [](const fs::path& dir) {
        std::error_code ec;
        return fs::is_regular_file(dir / "index.html", ec);
    };
    fs::path webDir = "web/dist";
    if (!hasFrontend(webDir)) webDir = "../web/dist";
    const std::string webRoot = dnx_u8str(webDir);
    if (hasFrontend(webDir)) {
        app.setDocumentRoot(webRoot);
        app.setImplicitPageEnable(true);
        app.setImplicitPage("index.html");
        app.setStaticFilesCacheTime(0);
        // drogon 只提供这些扩展名的文件。前 19 个是它的默认清单，另加皮肤图片所用的 webp。
        app.setFileTypes({"html", "js", "css", "xml", "xsl", "txt", "svg", "ttf", "otf", "woff2", "woff", "eot",
                          "png", "jpg", "jpeg", "gif", "bmp", "ico", "icns", "webp"});
        DICE_LOG_DEBUG_M("管理面板", "前端资源目录为「{}」。", webRoot);
        const std::string indexFile = dnx_u8str(webDir / "index.html");
        app.registerHandler("/", [indexFile](const drogon::HttpRequestPtr&,
                std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            auto response = drogon::HttpResponse::newFileResponse(indexFile);
            response->addHeader("Cache-Control", "no-cache");
            cb(response);
        }, {drogon::Get, drogon::Head});
    } else {
        DICE_LOG_WARN_M("管理面板", "前端资源目录「{}」不存在，请检查安装包是否完整。", webRoot);
    }

    // drogon 只按扩展名白名单提供静态文件，默认不含 json：manifest.json 一直被拒绝，
    // 浏览器因此从不提供「安装为应用」。单独以标准 MIME 提供清单，不放开其他 .json。
    if (hasFrontend(webDir)) {
        const std::string manifestFile = webRoot + "/manifest.json";
        app.registerHandler("/manifest.json", [manifestFile](const drogon::HttpRequestPtr&,
                std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            auto response = drogon::HttpResponse::newFileResponse(manifestFile, "", drogon::CT_CUSTOM,
                                                                  "application/manifest+json");
            response->addHeader("Cache-Control", "no-cache");
            cb(response);
        }, {drogon::Get, drogon::Head});
    }

    // Old /v1/ and /v2/ bookmarks from the dual-bundle era return to the root.
    // Registered handlers take precedence over leftover static directories.
    for (const char* legacy : {"/v1", "/v2", "/v1/", "/v2/", "/v1/index.html", "/v2/index.html"}) {
        app.registerHandler(legacy, [](const drogon::HttpRequestPtr& req,
                std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            auto response = drogon::HttpResponse::newRedirectionResponse(
                dice::webui::legacyEntryLocation(req->path(), req->query()));
            response->addHeader("Cache-Control", "no-store");
            cb(response);
        }, {drogon::Get, drogon::Head});
    }

    // (Removed dead SPA-fallback route table: the frontend uses hash routing,
    // so the browser only ever requests "/" — those per-path handlers never fired
    // and were already out of sync with the real routes.)

    // Console log mode: human-readable by default; raw JSON dump if configured.
    dice::OneBotV11Adapter::s_rawEventLog = configMgr.get<bool>("log/raw_events", false);
    // 自响应（用骰娘账号自身发指令自控）：默认关。
    dice::OneBotV11Adapter::s_respondSelf = configMgr.get<bool>("dice/respond_self", false);

    // 图片发送方式（[img,file=..] 发送期解析要读 dice/image_send 配置）。
    dice::imgsend::init(configMgr);

    // QQ 官方富媒体：本地文件现在走官方 upload_prepare 分片直传，不再依赖图床；
    // 发布器仅作为兼容性注册保留（generic=图床上传；local=public_base 直链）。
    dice::QQOfficialAdapter::setImagePublisher([&configMgr](const std::string& local) -> std::string {
        namespace ih = dice::imghost;
        const std::string m = ih::mode(configMgr);
        if (m == "generic") { auto u = ih::uploadGeneric(configMgr, local); return u.value_or(std::string()); }
        if (m == "local") {
            std::string norm = local; for (auto& c : norm) if (c == '\\') c = '/';
            if (norm.rfind("data/assets/", 0) == 0) return ih::resolveRef(configMgr, norm);
            if (norm.rfind("data/chat/images/", 0) == 0) {
                std::string base = ih::publicBase(configMgr);
                if (base.empty()) return {};
                if (base.back() == '/') base.pop_back();
                return base + "/api/chat/images/" + norm.substr(std::string("data/chat/images/").size());
            }
        }
        return {};
    });

    // ── 心跳上报 + 云黑名单服务（heart.dice.zone / cloudban.dice.zone）──
    // 单例 init 注入依赖；本地黑名单 CRUD 经回调转发到 cmdRouter（自带去重）。
    dice::heart::HeartService::instance().init(&configMgr, &adapterMgr, [st]() {
        long long total = 0;
        try {
            for (const auto& player : st->get_all<dice::PlayerProfileRow>())
                total += player.cmdCount;
        } catch (...) {}
        return total;
    }, [st](const std::string& qq) {
        namespace orm = sqlite_orm;
        try {
            auto rows = st->get_all<dice::PlayerProfileRow>(orm::where(
                orm::c(&dice::PlayerProfileRow::platform) == std::string("onebot_v11") and
                orm::c(&dice::PlayerProfileRow::userId) == qq), orm::limit(1));
            if (!rows.empty()) return rows.front().nickname;
        } catch (...) {}
        return std::string();
    });
    dice::cloudban::CloudbanService::instance().init(&configMgr,
        [&cmdRouter](int t, int l, const std::string& id) { return cmdRouter.cloudBanHas(t, l, id); },
        [&cmdRouter](int t, int l, const std::string& id, const std::string& r) { cmdRouter.cloudBanAdd(t, l, id, r); },
        [&cmdRouter](int t, int l, const std::string& id) { return cmdRouter.cloudBanRemove(t, l, id); },
        [&cmdRouter]() { return cmdRouter.banlistAll(); });
    // 主人 .blackqq/.blackgroup 主动拉黑 → 云黑上报（分享开启时；服务内部做门控与去重）。
    cmdRouter.onMasterBan = [](const std::string& tt, const std::string& id, const std::string& reason) {
        dice::cloudban::CloudbanService::instance().reportToCloud(tt, id, "other", reason);
    };

    // GitHub Release 更新服务：各平台管理器在核心完全退出后应用 pending。
    dice::update::UpdateService updateService(
        configMgr, [] { relaunchSelf(); },
        [&configMgr, &adapterMgr](const std::string& event, const std::string& message) {
            const int level = event == "update_error"
                ? dice::notice::kError : dice::notice::kImportant;
            dice::notice::notify(configMgr, adapterMgr, level, message, "", "", event);
        });
    // 骰主 .system update：与网页「检测与自动更新」走同一个更新服务。
    cmdRouter.updateControl = {
        [&updateService] { return updateService.status(); },
        [&updateService](std::string& error) { return updateService.requestCheck(true, error); },
        [&updateService](std::string& error) { return updateService.requestDownload(error); },
        [&updateService](std::string& error) { return updateService.requestInstall(error); },
    };

    // ── Register real REST API endpoints ─────────────────────
    // 主动重启通过更新器协调：自动安装已开启且包已就绪时，不必等定时窗口。
    app.registerHandler("/api/system/restart",
        [&updateService](const drogon::HttpRequestPtr&,
                        std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            std::string error;
            const bool accepted = updateService.requestManualRestart(error);
            auto response = drogon::HttpResponse::newHttpResponse();
            response->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            response->setBody(nlohmann::json{
                {"code", accepted ? 0 : 1}, {"message", accepted ? "restarting" : error}
            }.dump());
            cb(response);
        }, {drogon::Post});
    dice::utils::setStartupEpoch();
    dice::api::registerNetworkInfoRoutes(networkInfo);
    dice::api::registerApiRoutes(db, configMgr, adapterMgr, engine, cardDeck, replyManager, i18n, jsMod, luaMod,
                                 causalMgr, cooldownMgr, counterStore, personaMgr, updateService, cmdRouter);
    dice::mcp::Queries mcpQueries;
    mcpQueries.version = dice::releaseTag();
    mcpQueries.status = [](const dice::mcp::QueryContext& context) {
        context.checkpoint();
        return nlohmann::json{{"status", "running"}, {"version", dice::releaseTag()},
            {"uptime_seconds", (std::max)(int64_t(0), int64_t(std::time(nullptr) - dice::utils::getStartupEpoch()))}};
    };
    mcpQueries.help = [&cmdRouter, &configMgr](const std::string& query, int limit, const dice::mcp::QueryContext& context) {
        context.checkpoint();
        auto lower = [](std::string value) { for (char& c : value) if (c >= 'A' && c <= 'Z') c += 'a' - 'A'; return value; };
        const auto q = lower(query);
        nlohmann::json entries = nlohmann::json::array();
        size_t scanned = 0, bytes = 0;
        bool searchTruncated = false;
        cmdRouter.visitHelp(dice::localeFromString(configMgr.get<std::string>("i18n/default_locale", "zh-Hans")), "",
            [&](const dice::CommandRouter::HelpEntryView& entry) {
                context.checkpoint();
                if (++scanned > 10000 || entry.key.size() + entry.content.size() > 4 * 1024 * 1024 - bytes) { searchTruncated = true; return false; }
                bytes += entry.key.size() + entry.content.size();
                if (lower(entry.key).find(q) == std::string::npos && lower(entry.content).find(q) == std::string::npos) return true;
                size_t cut = (std::min)(entry.content.size(), size_t(2000));
                while (cut < entry.content.size() && cut > 0 && (static_cast<unsigned char>(entry.content[cut]) & 0xC0) == 0x80) --cut;
                entries.push_back({{"topic", entry.key}, {"source", entry.source},
                    {"content", entry.content.substr(0, cut)}, {"truncated", cut < entry.content.size()}});
                return entries.size() < static_cast<size_t>(limit);
            });
        context.checkpoint();
        return nlohmann::json{{"entries", entries}, {"search_truncated", searchTruncated}, {"content_is_untrusted_data", true}};
    };
    mcpQueries.card = [&db, &cardStore](int id, const dice::mcp::QueryContext& context) {
        context.checkpoint();
        auto* storage = db.getCardStorage();
        const auto row = storage ? storage->get_pointer<dice::CharacterCardRow>(id) : nullptr;
        context.checkpoint();
        if (!row) throw std::invalid_argument("人物卡不存在或已删除");
        const auto snapshot = cardStore.snapshotById(row->userId, id);
        context.checkpoint();
        if (!snapshot) throw std::invalid_argument("人物卡不存在、数据异常或来源不唯一");
        const auto meta = snapshot->data.value("__meta", nlohmann::json::object());
        if (!meta.is_object()) throw std::invalid_argument("人物卡读取权限配置异常");
        const std::string locks = "," + meta.value("locks", std::string()) + ",";
        if (locks.find(",r,") != std::string::npos) throw std::invalid_argument("人物卡已锁定读取");
        auto attributes = snapshot->data;
        for (auto it = attributes.begin(); it != attributes.end();) {
            context.checkpoint();
            if (it.key().rfind("__", 0) == 0) it = attributes.erase(it); else ++it;
        }
        return nlohmann::json{{"card_id", id}, {"user_id", row->userId}, {"name", snapshot->name},
            {"attributes", attributes}, {"expressions_evaluated", false}, {"content_is_untrusted_data", true}};
    };
    mcpQueries.cardOptions = [&db](const std::string& query, const dice::mcp::QueryContext& context) {
        context.checkpoint();
        nlohmann::json result = nlohmann::json::array();
        if (auto* storage = db.getCardStorage()) {
            using namespace sqlite_orm;
            const auto rows = storage->get_all<dice::CharacterCardRow>(
                where(like(&dice::CharacterCardRow::name, "%" + query + "%") || like(&dice::CharacterCardRow::userId, "%" + query + "%")),
                order_by(&dice::CharacterCardRow::id).desc(), limit(30));
            context.checkpoint();
            for (const auto& row : rows) { context.checkpoint(); result.push_back({{"card_id", row.id}, {"user_id", row.userId}, {"name", row.name}}); }
        }
        return result;
    };
    auto mcpService = std::make_shared<dice::mcp::Service>(configMgr,
        "data/audit/mcp.db", std::move(mcpQueries));
    auto mcpTransport = dice::mcp::registerRoutes(mcpService);
    DICE_LOG_DEBUG_M("管理面板", "管理 API 路由已注册。");

    // ── Playground test harness ──────────────────────────────
    // The chat UI lives in the React app (sidebar → 测试台). This is the
    // backend it calls: run a fake message through the command router.
    // ── 定时任务「立即执行」（#48 网页测试按钮）────────────────
    // 无视触发时刻/当日去重/因果条件直接执行动作（前端对 leave 任务有确认弹窗），
    // 不写 lastRun（手动执行不消耗当日的定时触发）。返回 conditionMet 供前端提示
    // 「当前条件不满足，定时触发时会被跳过」。
    app.registerHandler("/api/schedules/{1}/run",
        [&db, &cmdRouter](const drogon::HttpRequestPtr&,
                          std::function<void(const drogon::HttpResponsePtr&)>&& cb, const std::string& sid) {
            nlohmann::json out;
            try {
                auto* st = db.getStorage();
                int id = 0; try { id = std::stoi(sid); } catch (...) {}
                auto tk = st ? st->get_pointer<dice::ScheduledTaskRow>(id) : nullptr;
                if (!tk) { out = {{"code", 1}, {"message", "task not found"}}; }
                else {
                    // 单目标：无视条件强制执行，并回报 conditionMet 供前端提示；
                    // "*" 全群任务：任何时候都尊重条件（强制对所有群退群=自毁），
                    // conditionMet 恒 true，count 表示实际命中的群数。
                    bool condMet = tk->targetId == "*"
                        || cmdRouter.evalScheduledCondition(tk->condition, tk->platform, tk->targetType, tk->targetId);
                    int count = cmdRouter.execScheduledAction(*tk, /*force=*/true);
                    DICE_LOG_INFO_M("定时任务", "定时任务 '{}' 手动执行：count={} conditionMet={}", tk->name, count, condMet);
                    out = {{"code", 0}, {"data", {{"executed", count > 0}, {"count", count}, {"conditionMet", condMet}}}};
                }
            } catch (const std::exception& e) { out = {{"code", 1}, {"message", e.what()}}; }
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody(out.dump());
            cb(resp);
        }, {drogon::Post});

    // ── 自定义回复「真引擎测试」───────────────────────────────
    // 网页回复页的实时预览以前是前端自己模拟匹配：四种模式的语义全部和后端
    // 对不上（keyword 当成包含、前缀区分大小写、优先级还排反了）。这里直接
    // 问真引擎：candidates=按真实顺序的全部命中规则；rule=完整触发管线（范围/
    // 冷却）选中的那条（dry-run：不消耗冷却、不掷概率）；reply=渲染后的回复。
    app.registerHandler("/api/replies/test",
        [&cmdRouter, &replyManager](const drogon::HttpRequestPtr& req,
                                    std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            nlohmann::json out;
            try {
                auto body = nlohmann::json::parse(req->getBody());
                const std::string text = body.value("text", std::string());
                dice::Message msg;
                msg.id = "reply-test";
                msg.platform = body.value("platform", std::string("onebot_v11"));
                msg.adapterId = body.value("adapterId", std::string());
                msg.content = text; msg.rawContent = text; msg.displayContent = text;
                msg.senderId = body.value("userId", std::string("10001"));
                msg.senderName = body.value("nickname", std::string("\xe6\xb5\x8b\xe8\xaf\x95\xe5\x91\x98"));
                std::string gid = body.value("groupId", std::string());
                msg.type = gid.empty() ? dice::MessageType::kPrivate : dice::MessageType::kGroup;
                msg.targetId = gid.empty() ? msg.senderId : gid;

                dice::ReplyCtx rctx{msg.platform, gid, msg.senderId, msg.adapterId};
                // Global editing previews only global definitions; channel
                // previews include applicable global/platform/account rules.
                // Keep the renderer's real/default platform intact.
                const auto previewScope = body.value("scope", std::string());
                if (previewScope == "global") { rctx.platform.clear(); rctx.adapterId.clear(); }
                else if (!previewScope.empty() && previewScope != "adapter" && previewScope != "account")
                    throw std::invalid_argument("invalid reply preview scope");
                auto candidates = replyManager.matchMessage(text, rctx);
                nlohmann::json cand = nlohmann::json::array();
                for (auto& r : candidates)
                    cand.push_back({{"id", r.id}, {"priority", r.priority},
                                    {"matchType", dice::matchTypeToString(r.matchType)},
                                    {"matchContent", r.matchContent},
                                    {"prob", r.prob}, {"cooldownSec", r.cooldownSec}});
                auto pk = replyManager.pickReply(text, rctx, /*commit=*/false);
                nlohmann::json skipped = nlohmann::json::array();
                for (auto& s : pk.skipped) skipped.push_back({{"id", s.id}, {"reason", s.reason}});
                std::string rendered;
                if (pk.rule)
                    rendered = cmdRouter.renderReply(msg, replyManager.pickResult(*pk.rule),
                                                     pk.rule->matchContent, pk.rule->matchType, pk.rule->legacyReferences, pk.rule->sealTemplate);
                else if (!pk.notice.empty())
                    rendered = cmdRouter.renderReply(msg, pk.notice, "", dice::MatchType::kKeyword, pk.noticeLegacyReferences, pk.noticeSealTemplate);
                out = {{"code", 0}, {"data", {
                    {"matched", pk.rule.has_value()},
                    {"ruleId", pk.rule ? nlohmann::json(pk.rule->id) : nlohmann::json()},
                    {"prob", pk.rule ? pk.rule->prob : 100},
                    {"reply", rendered},
                    {"notice", !pk.notice.empty()},
                    {"noticeRuleId", pk.noticeRuleId},
                    {"candidates", cand},
                    {"skipped", skipped}
                }}};
            } catch (const std::exception& e) { out = {{"code", 1}, {"message", e.what()}}; }
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody(out.dump());
            cb(resp);
        }, {drogon::Post});

    app.registerHandler("/api/test/message",
        [&cmdRouter, &jsMod, &luaMod, &configMgr, &db, &adapterMgr, &makeAiTool, replyFallback, kbSearch](const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            nlohmann::json out;
            try {
                dice::LuaPluginManager::VirtualEventScope previewScope(luaMod);
                auto body = nlohmann::json::parse(req->getBody());
                dice::Message msg;
                msg.id         = "playground";
                msg.platform   = body.value("platform", std::string("onebot_v11"));
                msg.content    = body.value("text", std::string(""));
                msg.rawContent = body.value("rawContent", msg.content);   // 可带 CQ 图码测识图
                msg.displayContent = msg.content;
                msg.extra      = nlohmann::json::object();   // 与适配器入站一致，不能留 null
                msg.senderId   = body.value("userId", std::string("10001"));
                msg.senderName = body.value("nickname", std::string("\xe6\xb5\x8b\xe8\xaf\x95\xe5\x91\x98"));
                const std::string messageType =
                    body.value("messageType", std::string("group"));
                if (messageType == "private") {
                    msg.type     = dice::MessageType::kPrivate;
                    msg.targetId = msg.senderId;
                } else if (messageType == "channel") {
                    msg.type = dice::MessageType::kChannel;
                    msg.targetId = body.value(
                        "channelId", body.value("groupId", std::string("100001")));
                } else {
                    msg.type     = dice::MessageType::kGroup;
                    msg.targetId = body.value("groupId", std::string("100001"));
                }
                // Optional multi-bot targeting fields for testing.
                msg.selfId = body.value("selfId", std::string(""));
                msg.adapterId = body.value("adapterId", std::string(""));
                // 第三方登录的受限管理员只能以自己的 QQ 测试：指令会真实执行，不能借此冒充骰主或骰娘自身。
                std::string panelRole, panelQQ;
                try { panelRole = req->attributes()->get<std::string>("dn_role"); } catch (...) {}
                try { panelQQ = req->attributes()->get<std::string>("dn_qq"); } catch (...) {}
                if (panelRole == "admin") {
                    if (panelQQ.empty()) throw std::invalid_argument("restricted");
                    dice::sso::bindTestSender(msg, panelQQ, msg.type == dice::MessageType::kPrivate);
                }
                if (body.contains("role") && panelRole != "admin") msg.extra["role"] = body.value("role", std::string(""));
                if (body.contains("card")) msg.extra["card"] = body.value("card", std::string(""));   // 测试台注入群名片，验证 {card}/{nick}
                if (body.contains("atList") && body["atList"].is_array())
                    for (const auto& a : body["atList"])
                        if (a.is_string()) msg.atList.push_back(a.get<std::string>());

                std::optional<dice::Locale> forced;
                if (body.contains("locale") && body["locale"].is_string()) {
                    std::string lc = body["locale"].get<std::string>();
                    if (!lc.empty()) forced = dice::localeFromString(lc);
                }
                // 出站格式与 live 管线相同：优先用该平台的适配器（指定的或第一个同平台的），
                // 没有时按平台规则推断。
                std::shared_ptr<dice::IAdapter> formatAdapter = adapterMgr.getAdapter(msg.adapterId);
                if (!formatAdapter)
                    for (auto& a : adapterMgr.allAdapters())
                        if (a && a->platform() == msg.platform) { formatAdapter = a; break; }
                const dice::PresentationStyle replyStyle = formatAdapter
                    ? formatAdapter->effectivePresentationStyle() : dice::IAdapter::presentationStyle();
                dice::ContentFormat preferredReplyFormat = formatAdapter
                    ? formatAdapter->preferredReplyFormat(msg)
                    : dice::playground::defaultReplyFormat(msg.platform, replyStyle);
                if (cmdRouter.conversationPlainText(msg) || cmdRouter.isTextControl(msg))
                    preferredReplyFormat = dice::ContentFormat::kPlainText;
                dice::ContentFormat replyFormat = dice::ContentFormat::kPlainText;
                std::string reply;
                if (!cmdRouter.mentionsOtherKnownDiceBot(msg)
                    && (!cmdRouter.isForAnotherBot(msg) || pluginCommandMatches(jsMod, luaMod, cmdRouter, msg))
                    && !cmdRouter.isBlocked(msg)) {
                    bool disabled = cmdRouter.isGroupDisabled(msg);
                    bool forcedByAt = cmdRouter.listenAtWhenOff(msg)
                        && dice::CommandRouter::isAtSelf(msg) && !cmdRouter.isGroupLocked(msg);
                    bool replyOff = msg.type == dice::MessageType::kGroup && !msg.targetId.empty()
                                    && cmdRouter.isReplyDisabledFor(msg.platform, msg.targetId, msg.adapterId);
                    dice::CommandRouter::ReplyContext testContext{msg};
                    nlohmann::json testCommandInfo;
                    {
                        // 抛异常时也要结束捕获：线程局部状态会残留到这个 HTTP 线程的下一个请求。
                        struct CaptureEnd { bool open = true; ~CaptureEnd() { if (open) dice::I18n::endOutboundCapture(); } } capture;
                        dice::I18n::beginOutboundCapture(preferredReplyFormat, replyStyle);
                        reply = cmdRouter.handleMessage(testContext, forced);
                        testCommandInfo = reply.empty() ? nlohmann::json() : cmdRouter.takeCommandInfo();
                        capture.open = false;
                        replyFormat = dice::I18n::endOutboundCapture();
                    }
                    bool didCommand = !reply.empty();
                    if (!didCommand) testContext.character.reset();
                    std::string replySrc = "builtin";   // 来源分类（同 live 管线）
                    if (reply.empty() && (!disabled || forcedByAt)) {
                        reply = replyFallback(msg, replySrc);   // 与 live 完全同链（含因果规则）
                        replyFormat = dice::ContentFormat::kPlainText;
                    }
                    if (replySrc == "plugin_command") didCommand = true;
                    // 智能化阶段A：测试台也走 AI 对话（无其它回复+触发时），方便骰主预览。
                    // 测试台不读 chat.db 上下文（用空上下文），仅验证触发+生成+发送。
                    if (reply.empty() && !cmdRouter.lastShortcutHandled() && !disabled && !replyOff && !dice::aichat::mentionsOnlyOthers(msg) && (dice::aichat::enabled(configMgr) || dice::ainpc::enabled(configMgr))
                        && (msg.targetId.empty() || (cmdRouter.aiEnabledForGroup(msg.platform, msg.targetId)
                            && cmdRouter.aiWhitelistOk(msg.platform, msg.targetId, true)))) {  // 开关 + AI 白名单
                        bool atMe = !msg.selfId.empty()
                            && std::find(msg.atList.begin(), msg.atList.end(), msg.selfId) != msg.atList.end();
                        std::string gkNpc = msg.platform + ":" + msg.targetId;
                        dice::ainpc::Npc pnpc;
                        bool pNpcHit = dice::ainpc::enabled(configMgr)
                            && dice::ainpc::match(configMgr, gkNpc, dice::aichat::cleanForAi(configMgr, msg.content), pnpc);
                        dice::aichat::Trigger pKind = !pNpcHit && dice::aichat::enabled(configMgr)
                            ? dice::aichat::triggerKind(configMgr, msg.content, atMe) : dice::aichat::Trigger::None;
                        bool pDefaultHit = pKind != dice::aichat::Trigger::None;
                        std::string image;
                        if ((pNpcHit || pDefaultHit) && dice::aivision::enabled(configMgr) && !msg.rawContent.empty())
                            image = dice::aivision::describe(configMgr, msg.rawContent, dice::aichat::truncateChars(dice::aichat::cleanForAi(configMgr, msg.content), 300));
                        dice::aichat::TurnFocus focus;
                        if ((pNpcHit || pKind == dice::aichat::Trigger::Strong ||
                             (pDefaultHit && (msg.type == dice::MessageType::kGroup || dice::aichat::decisionEnabled(configMgr)))) &&
                            dice::aichat::planTurn(configMgr, {}, msg.senderName.empty() ? msg.senderId : msg.senderName,
                                dice::aichat::cleanForAi(configMgr, msg.content), image, pNpcHit ? pnpc.name : std::string(),
                                false, pNpcHit || atMe || msg.type != dice::MessageType::kGroup, pnpc.modelId, &focus, pnpc.persona) != dice::aichat::TurnAction::Reply)
                            pNpcHit = pDefaultHit = false;
                        if (pNpcHit || pDefaultHit) {
                            std::string sn = msg.senderName.empty() ? msg.senderId : msg.senderName;
                            // 阶段B/C：测试台也注入本群摘要 + 检索到的持久事实，便于预览记忆效果。
                            std::string memBg;
                            std::string gk = msg.platform + ":" + msg.targetId;
                            if (dice::aimemory::shortEnabled(configMgr) && !msg.targetId.empty())
                                memBg = dice::aimemory::currentSummary(db.getChatStorage(), "group", gk);
                            if (dice::aimemory::longEnabled(configMgr) && !msg.targetId.empty() && (!focus.recall || !focus.recall->empty())) {
                                auto facts = dice::aimemory::retrieveFacts(configMgr, db.getChatStorage(), "group", gk,
                                    focus.recall.value_or(dice::aichat::cleanForAi(configMgr, msg.content)));
                                if (!facts.empty()) {
                                    std::string fb = "\xe7\x9b\xb8\xe5\x85\xb3\xe8\xae\xb0\xe5\xbf\x86\xef\xbc\x9a\n";
                                    for (auto& f : facts) fb += "- " + f + "\n";
                                    memBg = memBg.empty() ? fb : (memBg + "\n" + fb);
                                }
                            }
                            if (!msg.targetId.empty() && dice::aimemory::longConf(configMgr).value("enabled", false))
                                memBg += dice::aimemory::glossary(db.getChatStorage(), gk, msg.content);
                            dice::aitools::ToolExec texec = dice::aitools::enabled(configMgr) ? makeAiTool(msg) : nullptr;
                            // A1：测试台注入 NPC 情绪记忆（只读预览，不更新好感）。
                            nlohmann::json pMood = nlohmann::json::object();
                            if (pNpcHit && pnpc.moodEnabled)
                                pMood = dice::ainpc::getMood(db.getChatStorage(), gkNpc, pnpc.id, msg.senderId);
                            std::string sysOv = pNpcHit ? dice::ainpc::systemPrompt(pnpc, pMood, sn) : std::string();
                            std::string modelOv = pNpcHit ? pnpc.modelId : std::string();
                            // 测试台也走图像识别注入（便于骰主预览）。
                            std::string pcur = dice::aichat::cleanForAi(configMgr, msg.content);
                            // 测试台同样走知识库（FAQ 直答 / 注入参考资料），便于预览。
                            std::string kbText;
                            std::string faqReply;
                            if (dice::kb::enabled(configMgr)) {
                                auto kr = kbSearch(msg, pcur, std::nullopt);
                                if (kr.faq && !pNpcHit) faqReply = kr.faq->text;
                                else kbText = dice::kb::KnowledgeBase::buildContext(kr.hits, dice::kb::optionsFrom(dice::kb::conf(configMgr)).maxChars);
                            }
                            std::string ar = !faqReply.empty() ? faqReply
                                : dice::aichat::generate(configMgr, {}, sn, pcur, memBg, texec, sysOv, modelOv, kbText, image);
                            if (!ar.empty()) { reply = ar; replyFormat = dice::ContentFormat::kPlainText; }
                        }
                    }
                    // Note: triggered broadcast is NOT applied here — the playground
                    // shouldn't consume a real broadcast push; it only fires on live
                    // group messages (see adapterMgr.onMessage above).
                    if (!reply.empty()) {
                        reply = cmdRouter.finalizeReply(msg, replySrc == "builtin" ? testContext.subject() : msg,
                                                        std::move(reply), replyFormat);
                        auto expanded = dice::presentation::expandComponents(reply, replyStyle, preferredReplyFormat, msg.platform == "qq_official");
                        reply = std::move(expanded.text);
                        if (expanded.usedMarkdown) replyFormat = dice::ContentFormat::kMarkdown;
                    }
                    // 测试台同样走 AI 润色 + 翻译（与 live 一致），方便骰主在
                    // 「指令测试」页直接预览效果；失败/破坏数字回退原文。
                    std::string aiCat = (replySrc == "plugin" || replySrc == "plugin_command") ? "plugin"
                                      : (replySrc == "reply")  ? "custom"
                                      : cmdRouter.lastReplyCategory();
                    if (!reply.empty()
                        && dice::aipolish::enabled(configMgr) && dice::aipolish::covers(configMgr, aiCat)) {
                        reply = dice::aipolish::polish(configMgr, msg.content, reply, replyFormat);
                    }
                    if (!reply.empty() && dice::aitrans::enabled(configMgr)) {
                        std::string tgt = cmdRouter.aiLangFor(msg);
                        if (!tgt.empty() && dice::aitrans::covers(configMgr, aiCat))
                            reply = dice::aitrans::translate(configMgr, tgt, reply, replyFormat);
                    }
                    cmdRouter.recordMessage(msg, reply, testCommandInfo);
                    // 测试台沿用统计行为，但绝不能伪造真实的群聊使用资格。
                    cmdRouter.recordPlayerActivity(msg, didCommand, false);
                }
                // 按平台出站规则转成用户实际看到的文字：纯文本平台去掉 Markdown，
                // Discord/KOOK 卡片保留 Markdown（markdown=true 时前端按富文本显示）。
                const bool plainOnly = preferredReplyFormat == dice::ContentFormat::kPlainText;
                bool markdown = false;
                if (!reply.empty()) {
                    auto shown = dice::playground::render(reply, replyFormat, msg.platform, msg.type, replyStyle, plainOnly);
                    markdown = shown["markdown"].get<bool>();
                    nlohmann::json segments = nlohmann::json::array();   // 分段预览
                    for (const auto& seg : cmdRouter.segmentReply(reply, msg.platform))
                        segments.push_back(dice::playground::render(seg, replyFormat, msg.platform, msg.type,
                            replyStyle, plainOnly)["text"]);
                    reply = shown["text"].get<std::string>();
                    out["segments"] = std::move(segments);
                }
                out["reply"]    = reply;
                out["markdown"] = markdown;
                out["matched"]  = !reply.empty();
            } catch (const std::exception& e) {
                out["error"] = e.what();
            }
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody(out.dump());
            cb(resp);
        }, {drogon::Post});

    // ── 可视化生成器：对未保存的规则包 JSON 实时测试一条指令 ──────────
    app.registerHandler("/api/rules/test",
        [&cmdRouter](const drogon::HttpRequestPtr& req,
                     std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            nlohmann::json out;
            try {
                auto body = nlohmann::json::parse(req->getBody());
                std::string content = body.value("content", std::string(""));
                std::string command = body.value("command", std::string(""));
                std::string nick    = body.value("nick", std::string(""));
                std::map<std::string, int> attrs;
                if (body.contains("attrs") && body["attrs"].is_object())
                    for (auto& [k, v] : body["attrs"].items())
                        if (v.is_number()) attrs[k] = v.get<int>();
                auto r = cmdRouter.testRulePackCommand(content, command, attrs, nick);
                out["code"] = 0; out["message"] = "ok";
                out["data"] = { {"matched", r.matched}, {"reply", r.reply}, {"status", r.status} };
            } catch (const std::exception& e) {
                out["code"] = 1; out["message"] = e.what();
            }
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody(out.dump());
            cb(resp);
        }, {drogon::Post});

    // ── Lua mod 管理（列表 / 启停 / 删除 / 重载）──────────────────
    {
        auto jsonResp = [](const nlohmann::json& out) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody(out.dump());
            return resp;
        };
        auto luaList = [&luaMod]() {
            nlohmann::json arr = nlohmann::json::array();
            for (auto& m : luaMod.mods()) {
                nlohmann::json help = nlohmann::json::array();
                for (auto& [topic, text] : m.helpdoc) help.push_back(topic);
                // 真实指令触发词（与帮助词条区分）：{trigger, kind} 列表。
                nlohmann::json cmds = nlohmann::json::array();
                for (auto& c : luaMod.commandsOf(m.name))
                    cmds.push_back({{"trigger", c.trigger}, {"kind", c.kind}});
                nlohmann::json item = {{"name", m.name}, {"title", m.title}, {"author", m.author},
                                       {"version", m.version}, {"brief", m.brief}, {"enabled", m.enabled},
                                       {"replies", m.replies}, {"scripts", m.scripts}, {"events", m.events}, {"helpTopics", help},
                                       {"commands", cmds},
                                       {"compatibilityWarnings", m.compatibilityWarnings},
                                       {"singleFile", m.singleFile}, {"ruleCompat", m.ruleCompat}};
                if (auto owner = dice::CommandRouter::pluginOwnerBundle("lua:" + m.name)) {
                    item["ownerBundle"] = owner->first;
                    item["ownerBundleFolder"] = owner->second;
                }
                arr.push_back(std::move(item));
            }
            return arr;
        };
        app.registerHandler("/api/mod/lua",
            [jsonResp, luaList](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                cb(jsonResp({{"code", 0}, {"message", "ok"}, {"data", luaList()}}));
            }, {drogon::Get});
        app.registerHandler("/api/mod/lua/toggle",
            [jsonResp, luaList, &luaMod](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                nlohmann::json out;
                try {
                    auto j = nlohmann::json::parse(req->getBody());
                    std::string name = j.value("name", std::string()); bool en = j.value("enabled", true);
                    if (name.empty()) { cb(jsonResp({{"code", 1}, {"message", "name required"}})); return; }
                    if (!luaMod.setModEnabled(name, en)) {
                        cb(jsonResp({{"code", 1}, {"message", "mod not found or rename failed"}})); return;
                    }
                    luaMod.reload();
                    dice::CommandRouter::reloadRulePacks({"rules", "data/rules"});
                    out = {{"code", 0}, {"message", "ok"}, {"data", luaList()}};
                } catch (const std::exception& e) { out = {{"code", 1}, {"message", e.what()}}; }
                cb(jsonResp(out));
            }, {drogon::Post});
        app.registerHandler("/api/mod/lua/delete",
            [jsonResp, luaList, &luaMod](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                nlohmann::json out;
                try {
                    auto j = nlohmann::json::parse(req->getBody());
                    std::string name = j.value("name", std::string());
                    if (name.empty()) { cb(jsonResp({{"code", 1}, {"message", "name required"}})); return; }
                    if (!luaMod.deleteMod(name)) {
                        cb(jsonResp({{"code", 1}, {"message", "mod not found or delete failed"}})); return;
                    }
                    luaMod.reload();
                    dice::CommandRouter::reloadRulePacks({"rules", "data/rules"});
                    out = {{"code", 0}, {"message", "ok"}, {"data", luaList()}};
                } catch (const std::exception& e) { out = {{"code", 1}, {"message", e.what()}}; }
                cb(jsonResp(out));
            }, {drogon::Post});
        app.registerHandler("/api/mod/lua/reload",
            [jsonResp, luaList, &luaMod](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                luaMod.reload();
                dice::CommandRouter::reloadRulePacks({"rules", "data/rules"});
                cb(jsonResp({{"code", 0}, {"message", "ok"}, {"data", luaList()}}));
            }, {drogon::Post});
        // 导入 Lua mod：上传 .lua/.json/.zip（base64）。归位语义见 LuaPluginManager::importUpload
        //（对齐原版：json+目录成对、一包多 mod、纯 json 查询类、仅 model/rulebook 的规则类都认）。
        app.registerHandler("/api/mod/lua/upload",
            [jsonResp, luaList, &luaMod, &configMgr](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                try {
                    auto j = nlohmann::json::parse(req->getBody());
                    std::string filename = j.value("filename", std::string("mod.zip"));
                    std::string content = j.value("content", std::string());
                    // dataURL 前缀（data:...;base64,）剥离
                    if (auto comma = content.find(",base64,"); comma != std::string::npos) content = content.substr(comma + 8);
                    else if (auto c2 = content.find(','); c2 != std::string::npos && content.rfind("data:", 0) == 0) content = content.substr(c2 + 1);
                    std::string bytes = drogon::utils::base64Decode(content);
                    const bool dryRun = j.value("dry_run", false);
                    std::string err; std::vector<std::string> names, perms, risks;
                    if (!dryRun) {
                        // 真正安装时才校验签名；预检只展示权限/风险。
                        std::string verr;
                        if (!dice::pluginverify::verify(configMgr.get<std::string>("dice/plugin_verify_key", ""),
                                                        bytes, j.value("signature", std::string()), verr)) {
                            cb(jsonResp({{"code", 1}, {"message", verr}}));
                            return;
                        }
                    }
                    if (!luaMod.importUpload(filename, bytes, &err, &names, dryRun, &perms, &risks)) {
                        cb(jsonResp({{"code", 1}, {"message", err}}));
                        return;
                    }
                    if (dryRun) {
                        cb(jsonResp({{"code", 0}, {"message", "ok"}, {"data", {{"dry_run", true}, {"permissions", perms}, {"risks", risks}}}}));
                        return;
                    }
                    luaMod.reload();
                    dice::CommandRouter::reloadRulePacks({"rules", "data/rules"});
                    cb(jsonResp({{"code", 0}, {"message", "ok"}, {"data", {{"mods", luaList()}, {"permissions", perms}, {"risks", risks}}}}));
                } catch (const std::exception& e) { cb(jsonResp({{"code", 1}, {"message", e.what()}})); }
            }, {drogon::Post});
    }

    // ── 插件分群启停（地基）：列出全部插件 + 在某群的启用状态；按群切换 ──
    {
        auto jResp = [](const nlohmann::json& out) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody(out.dump());
            return resp;
        };
        app.registerHandler("/api/groups/plugins",
            [jResp, &cmdRouter, &jsMod, &luaMod](const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                std::string platform = req->getParameter("platform");
                std::string group = req->getParameter("group");
                std::string adapterId = req->getParameter("adapterId");
                nlohmann::json arr = nlohmann::json::array();
                for (auto& m : luaMod.mods()) {
                    std::string id = "lua:" + m.name;
                    arr.push_back({{"id", id}, {"name", m.title.empty() ? m.name : m.title},
                                   {"kind", "lua"}, {"enabledGlobal", m.enabled},
                                   {"enabledInGroup", cmdRouter.isPluginSelectedInGroup(platform, group, id, adapterId)}});
                }
                for (auto& p : jsMod.listAll()) {
                    std::string file = p.file;
                    const std::string sfx = ".disabled";
                    if (file.size() > sfx.size() && file.substr(file.size() - sfx.size()) == sfx)
                        file = file.substr(0, file.size() - sfx.size());
                    std::string id = "js:" + file;
                    arr.push_back({{"id", id}, {"name", p.name.empty() ? file : p.name},
                                   {"kind", "js"}, {"enabledGlobal", p.enabled},
                                   {"enabledInGroup", cmdRouter.isPluginSelectedInGroup(platform, group, id, adapterId)}});
                }
                cb(jResp({{"code", 0}, {"message", "ok"}, {"data", {{"plugins", arr}}}}));
            }, {drogon::Get});
        app.registerHandler("/api/groups/plugins/toggle",
            [jResp, &cmdRouter](const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                try {
                    auto b = nlohmann::json::parse(req->getBody());
                    std::string platform = b.value("platform", std::string());
                    std::string group = b.value("group", std::string());
                    std::string id = b.value("pluginId", std::string());
                    bool enabled = b.value("enabled", true);
                    std::string adapterId = b.value("adapterId", std::string());
                    if (group.empty() || id.empty()) { cb(jResp({{"code", 1}, {"message", "group/pluginId required"}})); return; }
                    cmdRouter.setPluginEnabledInGroup(platform, group, id, enabled, adapterId);
                    cb(jResp({{"code", 0}, {"message", "ok"}}));
                } catch (const std::exception& e) { cb(jResp({{"code", 1}, {"message", e.what()}})); }
            }, {drogon::Post});
    }

    // ── 规则包 bundle 管理（data/rulepacks/<包>/）：列表 / 上传zip / 启停 / 删除 ──
    {
        namespace fs = std::filesystem;
        static std::mutex rulepackTxnMutex;
        static std::atomic<unsigned long long> rulepackTxnSeq{0};
        auto jResp = [](const nlohmann::json& out) {
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody(out.dump());
            return resp;
        };
        auto reloadPacks = [&luaMod, &jsMod]() -> std::string {
            try {
                dice::CommandRouter::reloadRulePacks({"rules", "data/rules"});
                dice::CommandRouter::loadHelpDocs();
                std::vector<std::string> luaDirs, jsDirs;
                dice::CommandRouter::packPluginDirs(luaDirs, jsDirs);
                luaMod.setExtraDirs(luaDirs); luaMod.reload();
                jsMod.setExtraDirs(jsDirs);
                jsMod.reload(jsMod.pluginDir().empty() ? "data/plugins/js" : jsMod.pluginDir());
                dice::CommandRouter::reloadJsGameSystems(jsMod.gameSystemTemplates());
                return {};
            } catch (const std::exception& e) {
                DICE_LOG_ERROR("Rule-pack hot reload failed without stopping service: {}", e.what());
                return e.what();
            } catch (...) {
                DICE_LOG_ERROR("Rule-pack hot reload failed without stopping service: unknown error");
                return "unknown reload error";
            }
        };
        auto bundleList = []() {
            nlohmann::json arr = nlohmann::json::array();
            std::shared_lock<std::shared_mutex> lk(dice::rulesLock());
            for (auto& b : dice::CommandRouter::rulePackBundles())
                arr.push_back({{"name", b.name}, {"folder", b.folder}, {"version", b.version},
                               {"author", b.author}, {"description", b.description}, {"enabled", b.enabled},
                               {"setKeys", b.setKeys}, {"ruleFiles", b.ruleFiles}, {"cmdCount", b.cmdCount},
                               {"helpdocEntries", b.helpdocEntries}, {"luaMods", b.luaMods}, {"jsPlugins", b.jsPlugins},
                               {"ruleNames", b.ruleNames}, {"helpdocFiles", b.helpdocFiles},
                               {"luaNames", b.luaNames}, {"jsNames", b.jsNames}});
            return arr;
        };
        auto safeFolder = [](const std::string& value) {
            if (value.empty() || value.size() > 128 || value == "." || value == "..") return false;
            if (value.back() == '.' || value.back() == ' ') return false;
            for (unsigned char c : value) {
                if (c < 0x20 || c == 0x7f || c == '<' || c == '>' || c == ':' || c == '"' ||
                    c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') return false;
            }
            std::string upper = value;
            std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return (char)std::toupper(c); });
            const auto dot = upper.find('.'); if (dot != std::string::npos) upper.resize(dot);
            static const std::unordered_set<std::string> reserved = {
                "CON", "PRN", "AUX", "NUL", "COM1", "COM2", "COM3", "COM4", "COM5", "COM6", "COM7", "COM8", "COM9",
                "LPT1", "LPT2", "LPT3", "LPT4", "LPT5", "LPT6", "LPT7", "LPT8", "LPT9"
            };
            return reserved.find(upper) == reserved.end();
        };
        auto safeArchiveEntry = [](std::string entry) {
            if (!entry.empty() && entry.back() == '\r') entry.pop_back();
            if (entry.empty() || entry.front() == '/' || entry.front() == '\\' || entry.find('\\') != std::string::npos ||
                entry.find(':') != std::string::npos || entry.find('\0') != std::string::npos) return false;
            std::istringstream parts(entry); std::string part;
            while (std::getline(parts, part, '/')) if (part.empty() || part == "." || part == "..") return false;
            return true;
        };
        auto nextTag = []() {
            const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count();
            return std::to_string(now) + "_" + std::to_string(rulepackTxnSeq.fetch_add(1));
        };        // 读取 ZIP central directory，在真正解压前限制总展开大小，并校验 central/local 文件名一致。
        // 这样恶意压缩包无法先把磁盘撑满再被事后检查。
        auto validateZipBytes = [safeArchiveEntry](const std::string& bytes, std::string& error) {
            auto u16 = [&](size_t p) -> uint16_t { return (uint16_t)((unsigned char)bytes[p] | ((unsigned char)bytes[p + 1] << 8)); };
            auto u32 = [&](size_t p) -> uint32_t { return (uint32_t)u16(p) | ((uint32_t)u16(p + 2) << 16); };
            auto sig = [&](size_t p, uint32_t value) { return p + 4 <= bytes.size() && u32(p) == value; };
            if (bytes.size() < 22) { error = "不是有效的 ZIP 文件"; return false; }
            const size_t minEocd = bytes.size() > 65557 ? bytes.size() - 65557 : 0;
            size_t eocd = bytes.size() - 22; bool found = false;
            for (;;) { if (sig(eocd, 0x06054b50u)) { found = true; break; } if (eocd == minEocd) break; --eocd; }
            if (!found || eocd + 22u + u16(eocd + 20) > bytes.size()) { error = "ZIP 目录损坏"; return false; }
            const uint16_t disk = u16(eocd + 4), centralDisk = u16(eocd + 6);
            const uint16_t entriesOnDisk = u16(eocd + 8), entryCount = u16(eocd + 10);
            const uint32_t centralSize = u32(eocd + 12), centralOffset = u32(eocd + 16);
            if (disk != 0 || centralDisk != 0 || entriesOnDisk != entryCount || entryCount == 0 || entryCount == 0xffffu ||
                centralSize == 0xffffffffu || centralOffset == 0xffffffffu) { error = "不支持分卷、空包或 ZIP64 规则包"; return false; }
            if (entryCount > 2048 || (uint64_t)centralOffset + centralSize > bytes.size()) { error = "ZIP 文件数量或目录范围异常"; return false; }
            size_t pos = centralOffset; uint64_t total = 0; std::unordered_set<std::string> names;
            for (uint16_t i = 0; i < entryCount; ++i) {
                if (!sig(pos, 0x02014b50u) || pos + 46 > bytes.size()) { error = "ZIP central directory 损坏"; return false; }
                const uint16_t flags = u16(pos + 8), method = u16(pos + 10);
                const uint32_t expanded = u32(pos + 24), localOffset = u32(pos + 42), external = u32(pos + 38);
                const uint16_t nameLen = u16(pos + 28), extraLen = u16(pos + 30), commentLen = u16(pos + 32);
                const size_t next = pos + 46u + nameLen + extraLen + commentLen;
                if (nameLen == 0 || next > bytes.size() || next > (uint64_t)centralOffset + centralSize) { error = "ZIP 文件名或目录项损坏"; return false; }
                std::string name = bytes.substr(pos + 46, nameLen);
                if (!safeArchiveEntry(name)) { error = "压缩包包含不安全的文件路径"; return false; }
                std::string folded = name; std::transform(folded.begin(), folded.end(), folded.begin(), [](unsigned char c) { return (char)std::tolower(c); });
                if (!names.insert(folded).second) { error = "压缩包包含重复或大小写冲突的文件路径"; return false; }
                if ((flags & 1u) != 0 || (method != 0 && method != 8)) { error = "规则包不支持加密或特殊压缩算法"; return false; }
                const unsigned unixMode = (external >> 16) & 0170000u;
                if (unixMode == 0120000u) { error = "规则包不允许包含符号链接"; return false; }
                total += expanded;
                if (total > 128u * 1024u * 1024u) { error = "规则包解压后不能超过 128 MiB"; return false; }
                if (!sig(localOffset, 0x04034b50u) || localOffset + 30 > bytes.size()) { error = "ZIP local header 损坏"; return false; }
                const uint16_t localNameLen = u16(localOffset + 26), localExtraLen = u16(localOffset + 28);
                if ((uint64_t)localOffset + 30u + localNameLen + localExtraLen > bytes.size() ||
                    bytes.compare(localOffset + 30, localNameLen, name) != 0) { error = "ZIP 文件名索引不一致"; return false; }
                pos = next;
            }
            return true;
        };
        app.registerHandler("/api/rulepacks",
            [jResp, bundleList](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                cb(jResp({{"code", 0}, {"message", "ok"}, {"data", {{"bundles", bundleList()}}}}));
            }, {drogon::Get});
        app.registerHandler("/api/rulepacks/upload",
            [jResp, bundleList, reloadPacks, safeFolder, validateZipBytes, nextTag, &jsMod, &luaMod](const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                std::lock_guard<std::mutex> transaction(rulepackTxnMutex);
                namespace fs = std::filesystem;
                fs::path zipPath, tmpDir, installed;
                std::error_code ec;
                auto cleanup = [&]() { if (!zipPath.empty()) fs::remove(zipPath, ec); if (!tmpDir.empty()) fs::remove_all(tmpDir, ec); };
                auto fail = [&](const std::string& message) { cleanup(); cb(jResp({{"code", 1}, {"message", message}})); };
                try {
                    auto j = nlohmann::json::parse(req->getBody());
                    std::string filename = j.value("filename", std::string("pack.zip"));
                    std::string content = j.value("content", std::string());
                    if (auto comma = content.find(",base64,"); comma != std::string::npos) content = content.substr(comma + 8);
                    else if (auto c2 = content.find(','); c2 != std::string::npos && content.rfind("data:", 0) == 0) content = content.substr(c2 + 1);
                    std::string bytes = drogon::utils::base64Decode(content);
                    constexpr size_t kMaxZipBytes = 32u * 1024u * 1024u;
                    if (bytes.empty()) { fail("规则包为空或 Base64 无效"); return; }
                    if (bytes.size() > kMaxZipBytes) { fail("规则包压缩文件不能超过 32 MiB"); return; }
                    fs::create_directories("data/rulepacks", ec);
                    if (ec) { fail("无法创建规则包目录：" + ec.message()); return; }
                    const std::string tag = nextTag();
                    zipPath = fs::path("data/rulepacks") / ("_imp_" + tag + ".zip");
                    tmpDir  = fs::path("data/rulepacks") / ("_imp_" + tag);
                    { std::ofstream f(zipPath, std::ios::binary); if (!f) { fail("无法保存上传文件"); return; }
                      f.write(bytes.data(), (std::streamsize)bytes.size()); if (!f) { fail("上传文件写入失败"); return; } }

                    std::string zipError;
                    if (!validateZipBytes(bytes, zipError)) { fail(zipError); return; }


                    fs::create_directories(tmpDir, ec);
                    if (ec || dice::backup::runArchive(
                                  dice::backup::archiveExtractCommand(zipPath, tmpDir)).exitCode != 0) {
                        fail("规则包解压失败"); return;
                    }
                    fs::remove(zipPath, ec); zipPath.clear();

                    size_t fileCount = 0; uintmax_t totalBytes = 0;
                    for (fs::recursive_directory_iterator it(tmpDir, fs::directory_options::skip_permission_denied, ec), end;
                         it != end; it.increment(ec)) {
                        if (ec) { fail("无法检查解压后的规则包"); return; }
                        const auto status = it->symlink_status(ec);
                        if (ec || fs::is_symlink(status)) { fail("规则包不允许包含符号链接"); return; }
                        if (fs::is_regular_file(status)) {
                            if (++fileCount > 2048) { fail("规则包文件数量超过 2048 个"); return; }
                            totalBytes += it->file_size(ec);
                            if (ec || totalBytes > 128u * 1024u * 1024u) { fail("规则包解压后不能超过 128 MiB"); return; }
                        }
                    }

                    auto hasManifest = [](const fs::path& d) { std::error_code e; return fs::is_regular_file(d / "pack.json", e); };
                    fs::path src;
                    if (hasManifest(tmpDir)) src = tmpDir;
                    else {
                        int dirs = 0; fs::path only;
                        for (auto& e : fs::directory_iterator(tmpDir, ec)) if (e.is_directory()) { ++dirs; only = e.path(); }
                        if (dirs == 1 && hasManifest(only)) src = only;
                    }
                    if (src.empty()) { fail("规则包必须在根目录或唯一子目录中包含 pack.json"); return; }

                    nlohmann::json manifest;
                    try { std::ifstream pf(src / "pack.json", std::ios::binary); manifest = nlohmann::json::parse(pf); }
                    catch (...) { fail("pack.json 不是有效的 JSON"); return; }
                    if (!manifest.is_object()) { fail("pack.json 必须是 JSON 对象"); return; }
                    const std::string displayName = manifest.value("name", std::string());
                    if (displayName.empty() || displayName.size() > 128) { fail("pack.json 的 name 必须为 1-128 字节"); return; }

                    std::vector<std::string> setKeys, newJsNames, newLuaNames;
                    auto addSetKeys = [&](const nlohmann::json& values, const std::string& field) {
                        if (!values.is_array()) throw std::runtime_error(field + " 必须是字符串数组");
                        for (const auto& value : values) {
                            if (!value.is_string() || value.get<std::string>().empty()) throw std::runtime_error(field + " 包含空值或非字符串");
                            const std::string key = value.get<std::string>();
                            if (key.size() > 64 || key.find_first_of(" \t\r\n") != std::string::npos)
                                throw std::runtime_error(field + " 的激活键不能超过 64 字节或包含空白");
                            if (std::none_of(setKeys.begin(), setKeys.end(), [&](const std::string& old) { return dice::utils::toLower(old) == dice::utils::toLower(key); }))
                                setKeys.push_back(key);
                        }
                    };
                    if (manifest.contains("setKeys")) addSetKeys(manifest["setKeys"], "pack.json.setKeys");

                    size_t supportedFiles = 0;
                    const fs::path rulesDir = src / "rules";
                    if (fs::is_directory(rulesDir, ec)) for (const auto& entry : fs::directory_iterator(rulesDir, ec)) {
                        if (!entry.is_regular_file()) continue;
                        const std::string file = dnx_u8str(entry.path().filename());
                        if (!(entry.path().extension() == ".json" || (file.size() > 14 && file.substr(file.size() - 14) == ".json.disabled"))) continue;
                        ++supportedFiles;
                        try {
                            std::ifstream f(entry.path(), std::ios::binary); auto rule = nlohmann::json::parse(f);
                            if (!rule.is_object()) throw std::runtime_error("not object");
                            if (rule.contains("set") && rule["set"].is_object() && rule["set"].contains("keys"))
                                addSetKeys(rule["set"]["keys"], file + ".set.keys");
                        } catch (const std::exception& e) { fail("规则文件 " + file + " 无效：" + e.what()); return; }
                    }
                    const fs::path helpDir = src / "helpdoc";
                    if (fs::is_directory(helpDir, ec)) for (fs::recursive_directory_iterator it(helpDir, ec), end; it != end; it.increment(ec)) {
                        if (ec) { fail("无法读取 helpdoc 目录"); return; }
                        if (!it->is_regular_file() || it->path().extension() != ".json") continue;
                        ++supportedFiles; const std::string file = dnx_u8str(it->path().filename());
                        try {
                            std::ifstream f(it->path(), std::ios::binary); auto doc = nlohmann::json::parse(f);
                            if (!doc.is_object() || !doc.contains("helpdoc") || !doc["helpdoc"].is_object()) throw std::runtime_error("缺少 helpdoc 对象");
                        } catch (const std::exception& e) { fail("帮助文件 " + file + " 无效：" + e.what()); return; }
                    }
                    const fs::path jsDir = src / "js";
                    if (fs::is_directory(jsDir, ec)) for (const auto& entry : fs::directory_iterator(jsDir, ec))
                        if (entry.is_regular_file() && entry.path().extension() == ".js") { ++supportedFiles; newJsNames.push_back(dnx_u8str(entry.path().filename())); }
                    const fs::path luaDir = src / "lua";
                    if (fs::is_directory(luaDir, ec)) for (const auto& entry : fs::directory_iterator(luaDir, ec)) {
                        if (entry.is_directory()) { ++supportedFiles; newLuaNames.push_back(dnx_u8str(entry.path().filename())); }
                        else if (entry.is_regular_file() && entry.path().extension() == ".lua") { ++supportedFiles; newLuaNames.push_back(dnx_u8str(entry.path().stem())); }
                    }
                    if (supportedFiles == 0) { fail("规则包没有可加载的 rules、helpdoc、lua 或 js 内容"); return; }
                    if (setKeys.empty()) { fail("规则包必须通过 pack.json.setKeys 或 rules/*.json 的 set.keys 声明至少一个激活键"); return; }
                    for (const auto& key : setKeys) if (auto owner = dice::CommandRouter::ruleSetKeyOwner(key)) {
                        fail("激活键 .set " + key + " 已被「" + *owner + "」使用"); return;
                    }
                    auto sameName = [](const std::string& a, const std::string& b) { return dice::utils::toLower(a) == dice::utils::toLower(b); };
                    for (const auto& file : newJsNames) {
                        if (auto owner = dice::CommandRouter::pluginOwnerBundle("js:" + file)) { fail("JS 插件 " + file + " 已属于规则包「" + owner->first + "」"); return; }
                        for (const auto& plugin : jsMod.listAll()) {
                            std::string existing = plugin.file; const std::string suffix = ".disabled";
                            if (existing.size() > suffix.size() && existing.substr(existing.size() - suffix.size()) == suffix) existing.resize(existing.size() - suffix.size());
                            if (sameName(existing, file)) { fail("JS 插件文件名冲突：" + file); return; }
                        }
                    }
                    for (const auto& name : newLuaNames) {
                        if (auto owner = dice::CommandRouter::pluginOwnerBundle("lua:" + name)) { fail("Lua 模组 " + name + " 已属于规则包「" + owner->first + "」"); return; }
                        for (const auto& mod : luaMod.mods()) if (sameName(mod.name, name)) { fail("Lua 模组名称冲突：" + name); return; }
                    }

                    std::string folder;
                    if (manifest.contains("id") && manifest["id"].is_string()) folder = manifest["id"].get<std::string>();
                    else if (src != tmpDir) folder = dnx_u8str(src.filename());
                    else { folder = dnx_u8str(fs::path(std::u8string(filename.begin(), filename.end())).filename()); const auto dot = folder.rfind('.'); if (dot != std::string::npos) folder.resize(dot); }
                    if (!safeFolder(folder)) { fail("规则包目录标识无效；可在 pack.json 中设置安全的 id"); return; }

                    fs::path dest = u8path("data/rulepacks/" + folder);
                    fs::path disabled = u8path("data/rulepacks/" + folder + ".disabled");
                    if (fs::exists(dest, ec) || fs::exists(disabled, ec)) {
                        fail("同标识规则包已存在，请先删除旧包再导入（不会自动覆盖）"); return;
                    }
                    fs::rename(src, dest, ec);
                    if (ec) {
                        ec.clear(); fs::path staging = u8path("data/rulepacks/_install_" + tag);
                        fs::copy(src, staging, fs::copy_options::recursive, ec);
                        if (ec) { fs::remove_all(staging, ec); fail("安装规则包失败：" + ec.message()); return; }
                        fs::rename(staging, dest, ec);
                        if (ec) { fs::remove_all(staging, ec); fail("安装规则包失败：" + ec.message()); return; }
                    }
                    installed = dest; cleanup();
                    if (const std::string reloadError = reloadPacks(); !reloadError.empty()) {
                        fs::remove_all(installed, ec); (void)reloadPacks();
                        cb(jResp({{"code", 1}, {"message", "规则包加载失败，安装已回滚：" + reloadError}})); return;
                    }
                    cb(jResp({{"code", 0}, {"message", "ok"}, {"data", {{"bundles", bundleList()}}}}));
                } catch (const std::exception& e) { fail(e.what()); }
            }, {drogon::Post});
        app.registerHandler("/api/rulepacks/toggle",
            [jResp, bundleList, reloadPacks, safeFolder](const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                std::lock_guard<std::mutex> transaction(rulepackTxnMutex);
                namespace fs = std::filesystem;
                try {
                    auto j = nlohmann::json::parse(req->getBody());
                    std::string folder = j.value("folder", std::string()); bool enable = j.value("enabled", true);
                    const std::string sfx = ".disabled"; std::string base = folder;
                    if (base.size() > sfx.size() && base.substr(base.size() - sfx.size()) == sfx) base.resize(base.size() - sfx.size());
                    if (!safeFolder(base)) { cb(jResp({{"code", 1}, {"message", "规则包目录标识无效"}})); return; }
                    fs::path on = u8path("data/rulepacks/" + base), off = u8path("data/rulepacks/" + base + sfx);
                    fs::path from = enable ? off : on, to = enable ? on : off; std::error_code ec;
                    if (!fs::is_directory(from, ec)) { cb(jResp({{"code", 1}, {"message", "规则包不存在或状态已改变"}})); return; }
                    if (fs::exists(to, ec)) { cb(jResp({{"code", 1}, {"message", "目标状态目录已存在，未执行覆盖"}})); return; }
                    fs::rename(from, to, ec);
                    if (ec) { cb(jResp({{"code", 1}, {"message", "切换失败：" + ec.message()}})); return; }
                    if (const std::string reloadError = reloadPacks(); !reloadError.empty()) {
                        ec.clear(); fs::rename(to, from, ec); (void)reloadPacks();
                        cb(jResp({{"code", 1}, {"message", "热重载失败，状态已回滚：" + reloadError}})); return;
                    }
                    cb(jResp({{"code", 0}, {"message", "ok"}, {"data", {{"bundles", bundleList()}}}}));
                } catch (const std::exception& e) { cb(jResp({{"code", 1}, {"message", e.what()}})); }
            }, {drogon::Post});
        app.registerHandler("/api/rulepacks/delete",
            [jResp, bundleList, reloadPacks, safeFolder, nextTag](const drogon::HttpRequestPtr& req,
                         std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
                std::lock_guard<std::mutex> transaction(rulepackTxnMutex);
                namespace fs = std::filesystem;
                try {
                    auto j = nlohmann::json::parse(req->getBody());
                    std::string folder = j.value("folder", std::string());
                    std::string base = folder; const std::string sfx = ".disabled";
                    if (base.size() > sfx.size() && base.substr(base.size() - sfx.size()) == sfx) base.resize(base.size() - sfx.size());
                    if (!safeFolder(base) || (folder != base && folder != base + sfx)) {
                        cb(jResp({{"code", 1}, {"message", "规则包目录标识无效"}})); return;
                    }
                    fs::path target = u8path("data/rulepacks/" + folder); std::error_code ec;
                    if (!fs::is_directory(target, ec)) { cb(jResp({{"code", 1}, {"message", "规则包不存在"}})); return; }
                    fs::path trash = u8path("data/.rulepack-trash-" + nextTag());
                    fs::rename(target, trash, ec);
                    if (ec) { cb(jResp({{"code", 1}, {"message", "无法暂存待删除规则包：" + ec.message()}})); return; }
                    if (const std::string reloadError = reloadPacks(); !reloadError.empty()) {
                        ec.clear(); fs::rename(trash, target, ec); (void)reloadPacks();
                        cb(jResp({{"code", 1}, {"message", "热重载失败，删除已回滚：" + reloadError}})); return;
                    }
                    fs::remove_all(trash, ec);
                    if (ec) DICE_LOG_WARN("Rule-pack trash cleanup failed: {}", ec.message());
                    cb(jResp({{"code", 0}, {"message", "ok"}, {"data", {{"bundles", bundleList()}}}}));
                } catch (const std::exception& e) { cb(jResp({{"code", 1}, {"message", e.what()}})); }
            }, {drogon::Post});
    }
    // ── Image asset upload + serve (for 发图 in dice text / replies) ──
    // POST /api/assets/upload  {filename, data:"<base64 or dataURL>"} → {url, code, name}
    app.registerHandler("/api/assets/upload",
        [imageResources](const drogon::HttpRequestPtr& req, std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
            nlohmann::json out;
            try {
                auto j = nlohmann::json::parse(req->getBody());
                std::string fn = j.value("filename", std::string("image.png"));
                std::string data = j.value("data", std::string(""));
                if (data.rfind("data:", 0) == 0) { auto c = data.find(','); if (c != std::string::npos) data = data.substr(c + 1); }
                std::string bytes = drogon::utils::base64Decode(data);
                if (bytes.empty()) { out = {{"code",1},{"message","空文件或无效 base64"}}; }
                else {
                    std::string ext = "png";
                    if (auto d = fn.find_last_of('.'); d != std::string::npos) ext = fn.substr(d + 1);
                    // sanitize ext to a short alnum token
                    std::string safeExt; for (char c : ext) if (std::isalnum((unsigned char)c) && safeExt.size() < 5) safeExt += (char)std::tolower((unsigned char)c);
                    if (safeExt.empty()) safeExt = "png";
                    std::string name = std::to_string((long long)std::time(nullptr)) + "_" +
                                       drogon::utils::genRandomString(6) + "." + safeExt;
                    auto resource = imageResources->upload(j.value("directory", std::string("shared")), name, bytes);
                    imageResources->addAlias("data/assets/" + name, resource["path"].get<std::string>());
                    resource["name"] = name;
                    out = {{"code",0},{"message","ok"},{"data",std::move(resource)}};
                    DICE_LOG_INFO("asset uploaded: {} ({} bytes)", name, bytes.size());
                }
            } catch (const std::exception& e) { out = {{"code",1},{"message", e.what()}}; }
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            resp->setBody(out.dump());
            cb(resp);
        }, {drogon::Post});

    // GET /api/assets/{name} — serve an uploaded image.
    app.registerHandler("/api/assets/{1}",
        [imageResources](const drogon::HttpRequestPtr&, std::function<void(const drogon::HttpResponsePtr&)>&& cb,
           const std::string& name) {
            // Reject path traversal.
            if (name.find("..") != std::string::npos || name.find('/') != std::string::npos || name.find('\\') != std::string::npos) {
                auto r = drogon::HttpResponse::newHttpResponse(); r->setStatusCode(drogon::k400BadRequest); cb(r); return;
            }
            const auto managed = imageResources->resolve("data/assets/" + name);
            if (!managed && imageResources->known("data/assets/" + name)) {
                auto r = drogon::HttpResponse::newHttpResponse(); r->setStatusCode(drogon::k404NotFound); cb(r); return;
            }
            auto path = managed.value_or(u8path("data/assets/" + name));
            if (!dice::migration_resources::safePath(imageResources->dataRoot(), path) || !std::filesystem::is_regular_file(path) || std::filesystem::file_size(path) > 128ULL * 1024 * 1024) {
                auto r = drogon::HttpResponse::newHttpResponse(); r->setStatusCode(drogon::k404NotFound); cb(r); return;
            }
            std::ifstream f(path, std::ios::binary);
            if (!f) { auto r = drogon::HttpResponse::newHttpResponse(); r->setStatusCode(drogon::k404NotFound); cb(r); return; }
            std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            std::string ext; if (auto d = name.find_last_of('.'); d != std::string::npos) ext = name.substr(d + 1);
            std::string mime = ext == "jpg" || ext == "jpeg" ? "image/jpeg" : ext == "gif" ? "image/gif"
                              : ext == "webp" ? "image/webp" : ext == "bmp" ? "image/bmp" : "image/png";
            auto resp = drogon::HttpResponse::newHttpResponse();
            resp->setContentTypeString(mime);
            resp->addHeader("X-Content-Type-Options", "nosniff");
            resp->addHeader("Content-Security-Policy", "sandbox; default-src 'none'");
            resp->setBody(std::move(body));
            cb(resp);
        }, {drogon::Get});

    // ── Deck file: read content + edit ────────────────────────
    // GET  /api/decks/file?name=xxx  → {content, meta: {version, author, date}, entries: [...]}
    // PUT  /api/decks/file           → {filename, content} → save + reload
    auto resolveDeckPath = [](bool bundled, const std::string& name) {
        const std::string root = bundled ? "decks/" : "data/decks/";
        std::filesystem::path path = u8path(root + name);
        if (!std::filesystem::exists(path)) {
            auto alternate = u8path("../" + root + name);
            if (std::filesystem::exists(alternate)) path = std::move(alternate);
        }
        return path;
    };
    auto deckFileHandler = [&cardDeck, resolveDeckPath](const drogon::HttpRequestPtr& req,
        std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        // The successful GET path checks out.value() before assigning fields.
        // A default-constructed JSON is null, on which value() throws.
        nlohmann::json out = nlohmann::json::object();
        try {
            if (req->method() == drogon::Get) {
                auto n = req->getParameter("name");
                if (n.empty()) { out["code"] = 1; out["message"] = "缺少 name 参数"; }
                else if (!dice::deck_files::isSafeDeckFilename(n)) {
                    out["code"] = 1; out["message"] = "牌堆文件名无效";
                }
                else {
                    const std::string source = req->getParameter("source");
                    std::filesystem::path rp;
                    std::string actualSource;
                    if (source == "builtin") {
                        rp = resolveDeckPath(true, n); actualSource = "builtin";
                    } else if (source == "user") {
                        rp = resolveDeckPath(false, n); actualSource = "user";
                    } else if (source.empty()) {
                        rp = resolveDeckPath(false, n); actualSource = "user";
                        if (!std::filesystem::exists(rp)) {
                            rp = resolveDeckPath(true, n); actualSource = "builtin";
                        }
                    } else {
                        out["code"] = 1; out["message"] = "无效的牌堆来源";
                    }
                    if (out.value("code", 0) == 0) {
                        std::ifstream f(rp);
                        if (!f) { out["code"] = 1; out["message"] = "文件不存在"; }
                        else {
                            std::string content((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
                            // YAML、TOML 与带注释的 JSON 以转换后的 JSON 显示和编辑。
                            if (dice::deck_files::jsonFilename(n) != n || !nlohmann::json::accept(content))
                                try { content = dice::deck_files::parseDeck(n, content).dump(2); } catch (const std::exception&) {}
                            nlohmann::json meta;
                            nlohmann::json entries = nlohmann::json::array();
                            try {
                                auto j = nlohmann::json::parse(content);
                                if (j.is_object()) {
                                    if (j.contains("_meta") && j["_meta"].is_object()) meta = j["_meta"];
                                    for (auto& [k, v] : j.items())
                                        if (k != "_meta" && v.is_array()) entries.push_back(k);
                                }
                            } catch (...) {}
                            out["code"] = 0; out["message"] = "ok";
                            out["data"] = {{"content", content}, {"meta", meta}, {"entries", entries},
                                           {"source", actualSource}, {"readonly", actualSource == "builtin"}};
                        }
                    }
                }
            } else if (req->method() == drogon::Put) {
                auto j = nlohmann::json::parse(req->getBody());
                std::string name = j.value("filename", "");
                std::string content = j.value("content", "");
                // 编辑其他格式的牌堆时保存成同名的 .json，原文件改名为 .bak 保留。
                const std::string original = name;
                if (dice::deck_files::isSafeDeckFilename(name)) name = dice::deck_files::jsonFilename(name);
                if (name.empty()) { out["code"] = 1; out["message"] = "缺少 filename"; }
                else if (original != name && std::filesystem::exists(resolveDeckPath(false, name))) {
                    out["code"] = 1; out["message"] = "已有同名的 .json 牌堆文件：" + name;
                }
                else if (!dice::deck_files::isSafeJsonFilename(name)) {
                    out["code"] = 1; out["message"] = "牌堆文件名无效";
                }
                else if (std::filesystem::exists(resolveDeckPath(true, name)) &&
                         !std::filesystem::exists(resolveDeckPath(false, name))) {
                    out["code"] = 1; out["message"] = "内置牌堆为只读；请先复制需要修改的条目";
                }
                else {
                    const std::string validationError = dice::legacyv2::validateDeckJson(content);
                    if (!validationError.empty()) {
                        out["code"] = 1; out["message"] = "牌堆 JSON 无效：" + validationError;
                    } else {
                        std::filesystem::create_directories("data/decks");
                        std::ofstream f(u8path("data/decks/" + name), std::ios::binary);
                        f << content;
                        f.close();
                        if (!f) { out["code"] = 1; out["message"] = "无法写入牌堆文件"; }
                        else {
                            if (original != name) {
                                std::error_code renameError;
                                std::filesystem::rename(resolveDeckPath(false, original), u8path("data/decks/" + original + ".bak"), renameError);
                            }
                            cardDeck.reload({"decks", "data/decks"});
                            out["code"] = 0; out["message"] = "ok";
                            out["data"] = {{"filename", name}, {"total_decks", (int)cardDeck.deckCount()}};
                        }
                    }
                }
            }
        } catch (const std::exception& e) { out["code"] = 1; out["message"] = e.what(); }
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
        resp->setBody(out.dump());
        cb(resp);
    };
    app.registerHandler("/api/decks/file", deckFileHandler, {drogon::Get, drogon::Put});

    // Copy one entry out of a bundled collection. This avoids freezing every
    // bundled entry in a full user-side copy when only one deck is customized.
    app.registerHandler("/api/decks/copy",
        [&cardDeck, resolveDeckPath](const drogon::HttpRequestPtr& req,
                                     std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        nlohmann::json out;
        try {
            const auto body = nlohmann::json::parse(req->getBody());
            const std::string sourceName = body.value("filename", "");
            const std::string entry = body.value("entry", "");
            const std::string targetName = body.value("targetFilename", "");
            if (!dice::deck_files::isSafeJsonFilename(sourceName) ||
                !dice::deck_files::isSafeJsonFilename(targetName)) {
                out = {{"code", 1}, {"message", "牌堆文件名无效"}};
            } else if (sourceName == targetName) {
                out = {{"code", 1}, {"message", "用户牌堆不能与内置合集使用同一文件名"}};
            } else if (entry.empty() || entry.front() == '_') {
                out = {{"code", 1}, {"message", "请选择可复制的牌堆条目"}};
            } else {
                const auto sourcePath = resolveDeckPath(true, sourceName);
                const auto targetPath = resolveDeckPath(false, targetName);
                if (!std::filesystem::is_regular_file(sourcePath)) {
                    out = {{"code", 1}, {"message", "内置牌堆文件不存在"}};
                } else if (std::filesystem::exists(targetPath)) {
                    out = {{"code", 1}, {"message", "同名用户牌堆文件已存在"}};
                } else {
                    std::ifstream input(sourcePath, std::ios::binary);
                    nlohmann::json source; input >> source;
                    if (!source.is_object() || !source.contains(entry) ||
                        !source[entry].is_array() || source[entry].empty()) {
                        out = {{"code", 1}, {"message", "内置牌堆中不存在该条目"}};
                    } else {
                        nlohmann::json copied = nlohmann::json::object();
                        copied[entry] = source[entry];
                        std::filesystem::create_directories("data/decks");
                        std::ofstream output(u8path("data/decks/" + targetName), std::ios::binary);
                        output << copied.dump(2) << '\n';
                        output.close();
                        if (!output) { out = {{"code", 1}, {"message", "无法写入用户牌堆"}}; }
                        else {
                            cardDeck.reload({"decks", "data/decks"});
                            out = {{"code", 0}, {"message", "ok"},
                                   {"data", {{"filename", targetName}, {"entry", entry},
                                             {"total_decks", (int)cardDeck.deckCount()}}}};
                        }
                    }
                }
            }
        } catch (const std::exception& e) { out = {{"code", 1}, {"message", e.what()}}; }
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
        resp->setBody(out.dump());
        cb(resp);
    }, {drogon::Post});

    // ── Deck file: delete user file only ──────────────────────
    app.registerHandler("/api/decks/file/{1}", [&cardDeck, resolveDeckPath](const drogon::HttpRequestPtr&,
        std::function<void(const drogon::HttpResponsePtr&)>&& cb, const std::string& name) {
        nlohmann::json out;
        try {
            if (!dice::deck_files::isSafeDeckFilename(name)) {
                out["code"] = 1; out["message"] = "牌堆文件名无效";
            } else {
                const auto userPath = resolveDeckPath(false, name);
                if (!std::filesystem::is_regular_file(userPath)) {
                    out["code"] = 1;
                    out["message"] = std::filesystem::is_regular_file(resolveDeckPath(true, name))
                        ? "内置牌堆为只读，不能删除" : "用户牌堆文件不存在";
                } else {
                    std::error_code rmEc;
                    if (std::filesystem::remove(userPath, rmEc) && !rmEc) {
                        cardDeck.reload({"decks", "data/decks"});
                        out["code"] = 0; out["message"] = "ok";
                    } else {
                        out["code"] = 1; out["message"] = "删除失败";
                    }
                }
            }
        } catch (const std::exception& e) { out["code"] = 1; out["message"] = e.what(); }
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
        resp->setBody(out.dump());
        cb(resp);
    }, {drogon::Delete});

    // ── Deck reload: re-scan decks/ + data/decks/ from disk (WebUI「重载」) ──
    // 修复：手动把 json 放进文件夹后点重载无效——之前重载只刷新列表、不重扫文件。
    app.registerHandler("/api/decks/reload", [&cardDeck](const drogon::HttpRequestPtr&,
        std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        cardDeck.reload({"decks", "data/decks"});
        nlohmann::json out{{"code", 0}, {"message", "ok"},
                           {"data", {{"total_decks", (int)cardDeck.deckCount()}}}};
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
        resp->setBody(out.dump());
        cb(resp);
    }, {drogon::Post});

    // ── 开机自启动（Windows，写 HKCU\...\Run）GET/PUT /api/system/autostart ──
    app.registerHandler("/api/system/autostart", [](const drogon::HttpRequestPtr& req,
        std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        nlohmann::json out{{"code", 0}, {"message", "ok"}};
        try {
            if (req->method() == drogon::Put) {
                auto j = nlohmann::json::parse(req->body());
                dice::setAutostart(j.value("enabled", false));
            }
            out["data"] = {{"enabled", dice::isAutostartEnabled()}};
        } catch (const std::exception& e) { out["code"] = 1; out["message"] = e.what(); }
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
        resp->setBody(out.dump());
        cb(resp);
    }, {drogon::Get, drogon::Put});

    // Installation-wide tray label: never scoped to an adapter/account. Use the actual bound port.
    auto traySettingsMutex = std::make_shared<std::mutex>();
    app.registerHandler("/api/system/tray", [&configMgr, port, traySettingsMutex](const drogon::HttpRequestPtr& req,
        std::function<void(const drogon::HttpResponsePtr&)>&& cb) {
        nlohmann::json out{{"code", 0}, {"message", "ok"}};
        try {
            // Concurrent settings windows must not persist one name but apply another.
            std::lock_guard<std::mutex> lock(*traySettingsMutex);
            if (req->method() == drogon::Put) {
                if (!dice::tray_settings::supported) throw std::runtime_error("托盘文字设置仅支持 Windows / Windows only");
                const auto body = nlohmann::json::parse(req->body());
                if (!body.is_object() || !body.contains("text") || !body["text"].is_string())
                    throw std::runtime_error("text 必须是字符串 / text must be a string");
                std::string text, error;
                if (!dice::tray_settings::normalize(body["text"].get<std::string>(), text, error))
                    throw std::runtime_error(error);
                const auto previous = configMgr.get<std::string>("dice/tray_text", "");
                configMgr.set("dice/tray_text", text);
                if (!configMgr.save()) {
                    configMgr.set("dice/tray_text", previous);
                    throw std::runtime_error("无法保存托盘文字 / Could not save tray text");
                }
                dice::updateSystemTrayText(text);
            }
            std::string text, error;
            dice::tray_settings::normalize(configMgr.get<std::string>("dice/tray_text", ""), text, error);
            out["data"] = {{"text", text}, {"port", port}, {"supported", dice::tray_settings::supported},
                {"tooltip", dice::tray_settings::tooltip(text, static_cast<uint16_t>(port))}};
        } catch (const std::exception& e) { out["code"] = 1; out["message"] = e.what(); }
        auto resp = drogon::HttpResponse::newHttpResponse();
        resp->setContentTypeCode(drogon::CT_APPLICATION_JSON);
        resp->setBody(out.dump());
        cb(resp);
    }, {drogon::Get, drogon::Put});

    DICE_LOG_DEBUG_M("管理面板", "指令测试接口已就绪，可从 WebUI 的测试台发送模拟指令。");

    // Start adapters after the event loop is running (WebSocket needs an active
    // loop). Adapters were already registered above; start each exactly ONCE here
    // (double-starting reverse-WS recreates its TcpServer and crashes trantor).
    app.getLoop()->runAfter(0.5, [&adapterMgr, &luaMod]() {
        adapterMgr.startAll();
        luaMod.startEventHooks();
    });

    // ── 聊天记录保留期清理（启动后 1 分钟 + 之后每 6 小时）──
    // 每条记录按其平台/适配器帐号的有效配置清理；历史记录没有 adapter_id 时
    // 退化为平台作用域。图片按所有有效配置中的最长保留期保守清理。
    {
        auto chatCleanup = [&db, &configMgr]() {
            auto* cst = db.getChatStorage(); if (!cst) return;
            try {
                const int64_t now = static_cast<int64_t>(std::time(nullptr));
                const nlohmann::json all = configMgr.getAll();
                namespace orm = sqlite_orm;
                int longestDays = 0; bool keepImagesForever = false;
                // 按平台与账号分别取保留期，在数据库内直接删除过期记录，不把聊天记录读入内存。
                for (const auto& [platform, adapterId] : cst->select(orm::distinct(orm::columns(
                         &dice::ChatMsgRow::platform, &dice::ChatMsgRow::adapterId)))) {
                    const auto settings = dice::scoped_settings::resolveSection(all, "dice", platform, adapterId);
                    const int days = settings.value("chat_retention_days", 7);
                    if (days <= 0) { keepImagesForever = true; continue; }
                    longestDays = (std::max)(longestDays, days);
                    cst->remove_all<dice::ChatMsgRow>(orm::where(
                        orm::c(&dice::ChatMsgRow::platform) == platform
                        and orm::c(&dice::ChatMsgRow::adapterId) == adapterId
                        and orm::c(&dice::ChatMsgRow::time) > 0
                        and orm::c(&dice::ChatMsgRow::time) < now - static_cast<int64_t>(days) * 86400));
                }
                if (!keepImagesForever && longestDays > 0)
                    dice::chatimg::pruneOld(now - static_cast<int64_t>(longestDays) * 86400);
            } catch (...) {}
        };
        app.getLoop()->runAfter(60.0, chatCleanup);
        app.getLoop()->runEvery(21600.0, chatCleanup);
    }
#if defined(__GLIBC__)
    // glibc 释放大块临时内存后不一定归还系统；定期整理，常驻内存才能在高峰过后回落。
    app.getLoop()->runEvery(300.0, [] { malloc_trim(0); });
#endif

    // ── 自动清理好友（N 天未在任何位置触发指令 → 删除好友）──
    // dice/friend_clean_days（0=关闭）。豁免：骰主/白名单(信任)用户/trustLevel>0。
    // 无玩家档案的好友跳过（无法判断，宁可不删）；lastCmdAt 为空回退 createdAt。
    {
        auto friendCleanup = [&db, &configMgr, &adapterMgr, &cmdRouter]() {
            int days = configMgr.get<int>("dice/friend_clean_days", 0);
            if (days <= 0) return;
            auto* st = db.getStorage(); if (!st) return;
            namespace orm = sqlite_orm;
            for (auto& a : adapterMgr.allAdapters()) {
                if (!a->isConnected() || !a->capabilities().value("friend_delete", false)) continue;
                for (const auto& uid : a->getFriendList()) {
                    if (uid.empty() || uid == a->getLoginId()) continue;
                    if (cmdRouter.isMasterUser(a->platform(), uid)) continue;   // 骰主豁免
                    if (cmdRouter.isUserWhitelisted(uid)) continue;             // 白名单(信任)豁免
                    try {
                        auto rows = st->get_all<dice::PlayerProfileRow>(orm::where(
                            orm::c(&dice::PlayerProfileRow::platform) == a->platform() and
                            orm::c(&dice::PlayerProfileRow::userId) == uid));
                        if (rows.empty()) continue;                             // 无档案 → 不判断
                        const auto& p = rows.front();
                        if (p.trustLevel > 0) continue;                         // 有信任等级豁免
                        std::string lastIso = p.lastCmdAt.empty() ? p.createdAt : p.lastCmdAt;
                        if (!dice::auto_cleanup::inactive(lastIso, days)) continue;
                        a->deleteFriend(uid);
                        DICE_LOG_INFO("自动清理好友：{}（{} 天无指令，最后 {}）", uid, days, lastIso);
                    } catch (...) {}
                }
            }
        };
        app.getLoop()->runAfter(300.0, friendCleanup);     // 启动 5 分钟后（等好友列表同步）
        app.getLoop()->runEvery(43200.0, friendCleanup);   // 之后每 12 小时

        auto groupCleanup = [&configMgr, &adapterMgr, &cmdRouter, &i18n, &localeResolver]() {
            const nlohmann::json all = configMgr.getAll();
            int leftCount = 0;
            for (const auto& adapter : adapterMgr.allAdapters()) {
                if (!adapter->isConnected() || !adapter->supportsGroupLeave()) continue;
                const nlohmann::json settings = dice::scoped_settings::resolveSection(
                    all, "dice", adapter->platform(), adapter->id());
                const int limit = settings.value("group_clear_limit", 20);
                const int maxSize = settings.value("max_group_size", 0);
                const int inactiveDays = settings.value("group_clean_days", 0);
                const bool leaveBlack = settings.value("leave_black_qq", false);
                if (inactiveDays <= 0 && maxSize <= 0 && !leaveBlack) continue;
                adapter->refreshGroupList();
                for (const auto& [groupId, groupName] : adapter->getGroupList()) {
                    if (limit > 0 && leftCount >= limit) return;
                    if (cmdRouter.groupCleanupExempt(adapter->platform(), groupId, adapter->id())) continue;
                    std::string reason;
                    auto leaveKind = dice::legacy_punish::CleanupLeave::Idle;
                    dice::I18n::Args leaveArgs;
                    const int members = adapter->getGroupMemberCount(groupId);
                    if (maxSize > 0 && members > maxSize) {
                        reason = "群规模 " + std::to_string(members) + " 超过上限 " + std::to_string(maxSize);
                        leaveKind = dice::legacy_punish::CleanupLeave::Oversize;
                        leaveArgs = {{"size", std::to_string(members)}, {"limit", std::to_string(maxSize)}};
                    } else if (leaveBlack) {
                        const std::string level = cmdRouter.blacklistQuitLevel(
                            adapter->platform(), groupId, adapter->id());
                        try {
                            for (const auto& member : adapter->getMembers(groupId)) {
                                if (!member.is_object() || !member.contains("user_id")) continue;
                                std::string uid = member["user_id"].is_string()
                                    ? member["user_id"].get<std::string>()
                                    : member["user_id"].is_number_integer()
                                        ? std::to_string(member["user_id"].get<int64_t>()) : std::string();
                                if (uid.empty() || !cmdRouter.isUserBlacklisted(uid)) continue;
                                const std::string role = member.value("role", std::string("member"));
                                if (level == "member" || role == "owner" || role == "admin") {
                                    reason = "存在黑名单用户 " + uid;
                                    leaveKind = (role == "owner" || role == "admin")
                                        ? dice::legacy_punish::CleanupLeave::BlackAdmin
                                        : dice::legacy_punish::CleanupLeave::BlackMember;
                                    leaveArgs = {{"user", uid}};
                                    break;
                                }
                            }
                        } catch (...) {}
                    }
                    if (reason.empty() && inactiveDays > 0) {
                        const int idle = cmdRouter.groupCommandIdleDays(
                            adapter->platform(), groupId, adapter->id());
                        if (idle >= inactiveDays) {
                            reason = std::to_string(idle) + " 天未使用指令";
                            leaveKind = dice::legacy_punish::CleanupLeave::Idle;
                            leaveArgs = {{"day", std::to_string(idle)}};
                        }
                    }
                    if (reason.empty()) continue;
                    dice::Message lm;
                    lm.platform = adapter->platform(); lm.targetId = groupId;
                    lm.type = dice::MessageType::kGroup; lm.adapterId = adapter->id();
                    const auto loc = localeResolver.resolve(lm);
                    const std::string text = cmdRouter.applySelf(lm,
                        i18n.tr(loc, dice::legacy_punish::cleanupLeaveKey(leaveKind), leaveArgs));
                    cmdRouter.sendGroupFarewellThenLeave(adapter, groupId, text,
                        "定期群聊清理", "group_auto_clean", reason);
                    ++leftCount;
                    const std::string label = groupName.empty() ? groupId : groupName + "(" + groupId + ")";
                    DICE_LOG_INFO("自动清理群聊：{}，{}，已发送退场消息并提交退群", label, reason);
                }
            }
        };
        app.getLoop()->runAfter(330.0, groupCleanup);
        app.getLoop()->runEvery(43200.0, groupCleanup);
        auto recordCleanup = [&configMgr, &cmdRouter]() {
            try {
                const auto [users, groups] = cmdRouter.cleanupLocalRecords(
                    configMgr.get<int>("dice/user_record_days", 0), configMgr.get<int>("dice/group_record_days", 0));
                if (users || groups) DICE_LOG_INFO("本地记录清理：清理 {} 条用户档案、{} 条群列表资料；未删除好友或退出群聊", users, groups);
            } catch (const std::exception& error) { DICE_LOG_ERROR("本地记录清理失败：{}", error.what()); }
        };
        app.getLoop()->runAfter(360.0, recordCleanup);
        app.getLoop()->runEvery(43200.0, recordCleanup);
    }

    // ── 旧「不活跃自动退群」配置 → 定时任务迁移 ─────────────────
    // 以前是写死每天 04:00 的独立代码路径（config dice/inactive_group_line 天），
    // 和「定时任务 condition=inactive>=N action=leave」重复且不可见。现在迁成
    // 一条 targetId="*"（全部群）的普通任务，网页定时任务页可见可改可停；
    // 迁移后把旧配置清零防止双跑（设置页该字段已移除）。
    try {
        int days = 0;
        {
            nlohmann::json all = configMgr.getAll();
            if (all.contains("dice") && all["dice"].contains("inactive_group_line"))
                days = all["dice"]["inactive_group_line"].get<int>();
        }
        if (days > 0) {
            if (auto* storage = db.getStorage()) {
                const std::string sysName = "\xe4\xb8\x8d\xe6\xb4\xbb\xe8\xb7\x83\xe8\x87\xaa\xe5\x8a\xa8\xe9\x80\x80\xe7\xbe\xa4";   // 不活跃自动退群
                bool exists = false;
                for (auto& tk : storage->get_all<dice::ScheduledTaskRow>())
                    if (tk.name == sysName) {
                        auto up = tk; up.condition = "inactive>=" + std::to_string(days); up.enabled = 1;
                        storage->update(up); exists = true; break;
                    }
                if (!exists) {
                    dice::ScheduledTaskRow tk;
                    tk.name = sysName; tk.platform = ""; tk.targetType = "group"; tk.targetId = "*";
                    tk.cronTime = "04:00"; tk.action = "leave";
                    tk.condition = "inactive>=" + std::to_string(days);
                    tk.content = ""; tk.enabled = 1;
                    storage->insert(tk);
                }
                configMgr.set<int>("dice/inactive_group_line", 0);
                configMgr.save();
                DICE_LOG_INFO("migrated inactive_group_line={} to scheduled task '*' leave", days);
            }
        }
    } catch (const std::exception& e) {
        DICE_LOG_ERROR("inactive_group_line migration failed: {}", e.what());
    }

    // ── 调度循环 (#48 定时任务，含迁移进来的不活跃自动退群)，每 30s 一跳 ──
    app.getLoop()->runEvery(30.0, [&db, &cmdRouter]() {
        auto* st = db.getStorage(); if (!st) return;
        const std::time_t now = std::time(nullptr);
        const std::tm lt = dice::utils::timezoneTm(now);
        const std::string curHM = dice::utils::formatTimeInTimezone(now, "%H:%M");
        const std::string curYMD = dice::utils::formatTimeInTimezone(now, "%Y-%m-%d");
        const int wday = lt.tm_wday;   // 0=周日

        // 定时任务：时刻已过、当天未触发、且在 60 分钟补发窗口内 → 发送。
        // 以前是 cronTime==curHM 的精确分钟匹配：事件循环卡顿/系统睡眠唤醒/DST
        // 跳变（如 02:30 在夏令时被整段跳过）越过那一分钟就整天漏发。补发窗口
        // 覆盖这些场景；停机超过窗口（如半天后才启动）不补发——早安消息深夜才
        // 补发出来更糟——标记当日已处理并留日志。
        try {
            auto hmMin = [](const std::string& s) -> int {   // "HH:MM" → 分钟数；畸形 → -1
                if (s.size() != 5 || s[2] != ':') return -1;
                for (int i : {0, 1, 3, 4}) if (s[i] < '0' || s[i] > '9') return -1;
                return ((s[0]-'0')*10 + (s[1]-'0')) * 60 + (s[3]-'0')*10 + (s[4]-'0');
            };
            const int nowMin = hmMin(curHM);
            // "YYYY-MM-DD HH:MM" → epoch 秒；畸形 → -1（interval 型 lastRun 用）。
            auto parseYmdHm = [](const std::string& s) -> int64_t {
                if (s.size() != 16 || s[4] != '-' || s[7] != '-' || s[10] != ' ' || s[13] != ':') return -1;
                std::tm tm{};
                try { tm.tm_year = std::stoi(s.substr(0, 4)) - 1900;
                      tm.tm_mon  = std::stoi(s.substr(5, 2)) - 1;
                      tm.tm_mday = std::stoi(s.substr(8, 2));
                      tm.tm_hour = std::stoi(s.substr(11, 2));
                      tm.tm_min  = std::stoi(s.substr(14, 2)); } catch (...) { return -1; }
                tm.tm_isdst = -1;
                std::time_t t = std::mktime(&tm);
                return t <= 0 ? -1 : static_cast<int64_t>(t);
            };
            auto fire = [&](dice::ScheduledTaskRow& tk) {
                // 执行（含 targetId="*" 全群展开，条件逐群评估；leave 内部已通知骰主）。
                int done = cmdRouter.execScheduledAction(tk, /*force=*/false);
                if (done <= 0) return;
                DICE_LOG_INFO_M("定时任务", "定时任务 fired: {} -> {}:{} ({} target(s))",
                              tk.name, tk.platform.empty() ? "any" : tk.platform, tk.targetId, done);
                if (tk.action != "leave") {
                    // B：定时任务触发通知骰主。
                    dice::ProcessingOrigin origin;
                    origin.platform=tk.platform;origin.adapterId=tk.adapterId;origin.entry="自动定时任务";
                    origin.targetId=tk.targetId;origin.targetType=tk.targetType=="private"?"user":"group";
                    dice::ProcessingScope taskScope(dice::ProcessingContext{{{"定时任务",tk.name,"",tk.action}},"计划触发","已提交执行",origin});
                    cmdRouter.notifyMasters(dice::notice::kImportant,
                        "定时任务「" + tk.name + "」已提交执行。\n任务 ID：" + std::to_string(tk.id)
                            + "\n动作：" + dice::notice::scheduledActionName(tk.action) + "\n已处理目标数：" + std::to_string(done)
                            + (tk.content.empty()?"":"\n任务内容："+dice::notice::triggerText(tk.content))
                            + "\n说明：提交执行不代表平台已经确认送达，实际发送结果请查看消息日志。",
                        "schedule", tk.adapterId);
                }
            };
            for (auto& tk : st->get_all<dice::ScheduledTaskRow>()) {
                if (!tk.enabled) continue;

                // ── interval：每 N 分钟（lastRun 存 "YYYY-MM-DD HH:MM"）──
                if (tk.triggerType == "interval") {
                    if (tk.intervalMin <= 0) continue;
                    int64_t last = parseYmdHm(tk.lastRun);
                    if (last < 0) {   // 无/坏时间戳 → 从现在起算一个间隔（防导入老数据立刻触发）
                        tk.lastRun = curYMD + " " + curHM; st->update(tk); continue;
                    }
                    if (static_cast<int64_t>(now) - last < static_cast<int64_t>(tk.intervalMin) * 60) continue;
                    tk.lastRun = curYMD + " " + curHM; st->update(tk);
                    fire(tk);
                    continue;
                }

                // ── once：onceDate 当天 cronTime 执行一次后自动停用 ──
                if (tk.triggerType == "once") {
                    if (!tk.lastRun.empty()) continue;   // 已执行/已标记
                    if (tk.onceDate != curYMD) {
                        if (!tk.onceDate.empty() && tk.onceDate < curYMD) {   // 停机跨过了整天
                            tk.lastRun = curYMD + " " + curHM; tk.enabled = 0; st->update(tk);
                            DICE_LOG_INFO_M("定时任务", "单次定时任务 '{}' 已过期（{}），标记完成并停用", tk.name, tk.onceDate);
                        }
                        continue;
                    }
                    const int dueMin = hmMin(tk.cronTime);
                    if (dueMin < 0 || nowMin < dueMin) continue;
                    tk.lastRun = curYMD + " " + curHM; tk.enabled = 0; st->update(tk);   // 单次：跑完即停用
                    if (nowMin - dueMin > 60) {
                        DICE_LOG_INFO_M("定时任务", "单次定时任务 '{}' 超过补发窗口（迟 {} 分钟），跳过并停用", tk.name, nowMin - dueMin);
                        continue;
                    }
                    fire(tk);
                    continue;
                }

                // ── daily（默认）：每日 cronTime + 星期过滤 ──
                if (tk.lastRun == curYMD) continue;
                const int dueMin = hmMin(tk.cronTime);
                if (dueMin < 0 || nowMin < dueMin) continue;   // 畸形时刻 / 今天还没到点
                if (!tk.days.empty()) {
                    bool ok = false; std::stringstream ss(tk.days); std::string d;
                    while (std::getline(ss, d, ',')) { try { if (!d.empty() && std::stoi(d) == wday) { ok = true; break; } } catch (...) {} }
                    if (!ok) continue;
                }
                tk.lastRun = curYMD; st->update(tk);   // 当天已评估（防 30s 重复触发），无论条件是否满足
                if (nowMin - dueMin > 60) {
                    DICE_LOG_INFO_M("定时任务", "定时任务 '{}' 超过补发窗口（迟 {} 分钟），今日跳过", tk.name, nowMin - dueMin);
                    continue;
                }
                fire(tk);
            }
        } catch (...) {}
        // 注：原「每天 04:00 硬编码不活跃自动退群」已并入定时任务——启动时把
        // config dice/inactive_group_line 迁移为一条 targetId="*" 的可管理任务。
    });

    // ── 自动备份：按间隔或每日时刻执行，按保留天数清理旧档案 ──
    auto autoBackupTick = [&db, &configMgr]() {
        try {
            if (!configMgr.get<bool>("backup/auto_enabled", true)) return;
            const std::time_t now = std::time(nullptr);
            const long long last = configMgr.get<long long>("backup/auto_last_at", 0);
            const std::string schedule = configMgr.get<std::string>("backup/auto_schedule", "interval");
            bool due = false;
            if (schedule == "daily") {
                const std::string at = configMgr.get<std::string>("backup/auto_daily_time", "04:00");
                if (at.size() != 5 || at[2] != ':') return;
                const int dueMin = std::stoi(at.substr(0, 2)) * 60 + std::stoi(at.substr(3, 2));
                const std::tm current = dice::utils::timezoneTm(now);
                std::tm previous{};
                if (last > 0) previous = dice::utils::timezoneTm(static_cast<std::time_t>(last));
                const int currentMin = current.tm_hour * 60 + current.tm_min;
                due = currentMin >= dueMin && (last <= 0 || current.tm_year != previous.tm_year || current.tm_yday != previous.tm_yday);
            } else {
                const int hours = configMgr.get<int>("backup/auto_interval_hours", 24);
                due = last <= 0 || static_cast<long long>(now) - last >= static_cast<long long>(hours) * 3600;
            }
            if (!due) return;
            const auto selection = dice::backup::Selection::fromJson(
                configMgr.get<dice::json>("backup/auto_selection", dice::json::object()));
            std::filesystem::path archive; std::string error;
            if (!dice::backup::createArchive(db, configMgr.configPath(), archive, error, selection, true)) {
                DICE_LOG_ERROR_M("备份", "自动备份未完成：{}", error); return;
            }
            configMgr.set<long long>("backup/auto_last_at", static_cast<long long>(now));
            configMgr.save();
            dice::backup::cleanupArchives(configMgr.get<int>("backup/auto_keep_days", 7));
            DICE_LOG_SUCCESS_M("备份", "自动备份创建完成：{}。", archive.string());
        } catch (const std::exception& e) { DICE_LOG_ERROR_M("备份", "自动备份未完成：{}", e.what()); }
    };
    app.getLoop()->runAfter(20.0, autoBackupTick);
    app.getLoop()->runEvery(60.0, autoBackupTick);

    // Keep DB/config writes out of protocol callbacks. Only rows with a newly
    // learned name need I/O; the conditional update never replaces a manual alias.
    app.getLoop()->runEvery(3.0, [st, &adapterMgr, &configMgr]() {
        if (!st) return;
        try {
            std::vector<std::pair<dice::AdapterPtr, std::string>> pending;
            for (const auto& adapter : adapterMgr.allAdapters()) {
                const auto name = adapter->pendingLoginDisplayName();
                if (name.empty()) continue;
                const int id = std::stoi(adapter->id());
                namespace orm = sqlite_orm;
                using Row = dice::AdapterRow;
                st->update_all(orm::set(orm::assign(&Row::name, name)),
                    orm::where(orm::c(&Row::id) == id and orm::c(&Row::name) == std::string()));
                auto row = st->get_pointer<Row>(id);
                if (row && row->name == name) pending.emplace_back(adapter, name);
            }
            if (!pending.empty()) {
                dice::api::persistAdaptersToConfig(st, configMgr);
                for (const auto& [adapter, name] : pending) adapter->acceptLoginDisplayName(name);
            }
        } catch (const std::exception& e) { DICE_LOG_WARN("保存适配器登录名称失败：{}", e.what()); }
    });

    // Persist a lightweight adapter-availability sample every five minutes.
    // Only aggregate counts are stored; no message or account content is kept.
    auto onlineSampleTick = [st, &adapterMgr, &configMgr]() {
        try {
            dice::OnlineSampleRow sample;
            sample.sampledAt = dice::heart::nowUtcIso();
            for (const auto& adapter : adapterMgr.allAdapters()) {
                ++sample.totalCount;
                if (adapter->isConnected()) ++sample.onlineCount;
                dice::AdapterOnlineSampleRow adapterSample;
                adapterSample.sampledAt = sample.sampledAt;
                adapterSample.adapterId = adapter->id();
                adapterSample.platform = adapter->platform();
                adapterSample.connected = adapter->isConnected() ? 1 : 0;
                st->insert(adapterSample);
            }
            st->insert(sample);
            const auto now = std::time(nullptr);
            const auto snapshot = dice::sysinfo::HistorySampler::instance().latest();
            st->replace(dice::PerformanceSampleRow{now, snapshot.cpuLoadPct,
                static_cast<int64_t>(snapshot.memUsedMB), static_cast<int64_t>(snapshot.procMemMB)});

            // Expire dated aggregates once per server day, or on a retention change.
            const int rolls = configMgr.get<int>("dice/roll_stats_keep_days", 0);
            const int performance = configMgr.get<int>("dice/performance_keep_days", 30);
            const auto policy = std::make_tuple(dice::utils::formatTimeInTimezone(now, "%Y-%m-%d"), rolls, performance);
            static std::tuple<std::string, int, int> previousPolicy;
            if (policy != previousPolicy) {
                namespace orm = sqlite_orm;
                st->transaction([&] {
                    if (rolls > 0 && rolls <= 3650) {
                        const auto day = dice::utils::formatTimeInTimezone(now - (rolls - 1) * 86400LL, "%Y-%m-%d");
                        st->remove_all<dice::UsageHourRow>(orm::where(orm::c(&dice::UsageHourRow::day) < day));
                        st->remove_all<dice::UsageScopeRow>(orm::where(orm::c(&dice::UsageScopeRow::day) < day));
                        st->remove_all<dice::ScopedDiceFaceStatRow>(orm::where(orm::c(&dice::ScopedDiceFaceStatRow::day) < day));
                    }
                    if (performance > 0 && performance <= 3650) {
                        const auto first = dice::utils::formatTimeInTimezone(now - (performance - 1) * 86400LL, "%Y-%m-%d");
                        const auto cutoff = dice::utils::parseIsoUtcToEpoch(first + "T00:00:00") - dice::utils::effectiveTimezoneOffsetMinutes() * 60;
                        st->remove_all<dice::PerformanceSampleRow>(orm::where(orm::c(&dice::PerformanceSampleRow::sampledAt) < cutoff));
                    }
                    return true;
                });
                previousPolicy = policy;
            }
            const std::time_t cutoff = std::time(nullptr) - 90LL * 24 * 60 * 60;
            std::tm utc{};
#if defined(_WIN32)
            gmtime_s(&utc, &cutoff);
#else
            gmtime_r(&cutoff, &utc);
#endif
            char cutoffIso[24];
            std::strftime(cutoffIso, sizeof(cutoffIso), "%Y-%m-%dT%H:%M:%SZ", &utc);
            st->remove_all<dice::OnlineSampleRow>(sqlite_orm::where(
                sqlite_orm::c(&dice::OnlineSampleRow::sampledAt) < std::string(cutoffIso)));
            st->remove_all<dice::AdapterOnlineSampleRow>(sqlite_orm::where(
                sqlite_orm::c(&dice::AdapterOnlineSampleRow::sampledAt) < std::string(cutoffIso)));
        } catch (const std::exception& e) {
            DICE_LOG_DEBUG("online statistics sample failed: {}", e.what());
        }
    };
    app.getLoop()->runAfter(10.0, onlineSampleTick);
    app.getLoop()->runEvery(300.0, onlineSampleTick);

    // ── 心跳上报 + 云黑同步：启动后首跳 + 每 60s 驱动（服务内部按各自 interval 自行节流）──
    app.getLoop()->runAfter(15.0, [] { dice::heart::HeartService::instance().tick(); });      // 上线立即报（等 adapter 连上）
    app.getLoop()->runAfter(60.0, [] { dice::cloudban::CloudbanService::instance().tick(); }); // 首次云黑同步
    app.getLoop()->runEvery(60.0, [] {
        dice::heart::HeartService::instance().tick();
        dice::cloudban::CloudbanService::instance().tick();
    });

    // Release 自动检查：启动后延迟执行，之后由服务按设置的小时间隔自行节流。
    app.getLoop()->runAfter(20.0, [&updateService] { updateService.tick(); });
    app.getLoop()->runEvery(60.0, [&updateService] { updateService.tick(); });
    // System tray icon (Windows): 打开应用目录 / 显示·隐藏控制台 / 打开网页面板 / 退出。
    // 默认启动即最小化到托盘（隐藏控制台+弹气泡+禁用其X）；config dice/console_start_hidden=false 可保留旧行为（启动就显示控制台）。
    // 由 Dice!Next App 拉起时托盘归 App 管，App 退出时通过具名事件通知这里正常关闭。
    bool startHidden = configMgr.get<bool>("dice/console_start_hidden", true);
    const auto stopServer = [] {
        g_running.store(false);
        drogon::app().quit();   // unblock app.run() so we shut down cleanly
    };
    if (dice::app_host::watchStop(stopServer)) {
        DICE_LOG_INFO_M("系统", "由 Dice!Next App 启动，托盘与退出由 App 管理。");
    } else {
        dice::startSystemTray(static_cast<uint16_t>(port), stopServer, startHidden,
                              configMgr.get<std::string>("dice/tray_text", ""));
    }
    configMgr.onConfigChanged([&configMgr] {
        dice::updateSystemTrayText(configMgr.get<std::string>("dice/tray_text", ""));
    });

    DICE_LOG_SUCCESS_M("系统", "初始化完成，开始提供服务；控制台按 Ctrl+C 可正常退出。");
    imageResources->startMigration();
    dice::crashdiag::setPhase("running");
    cmdRouter.feedbackCenter().start();
    app.run();
    cmdRouter.feedbackCenter().stop();
    mcpTransport.reset(); // Join read-only MCP workers before their stores close.

    // ── 10. Graceful shutdown ────────────────────────────────
    DICE_LOG_INFO_M("系统", "收到退出请求，正在保存数据并停止后台任务、断开平台连接。");

    // 正常退出时同步报一次 offline（max-time 5s，服务端据此结算在线时长）。
    dice::heart::HeartService::instance().shutdownReport();

    if (hotReload) {
        hotReload->stop();
        delete hotReload;
        hotReload = nullptr;
    }

    // Drain the active (time-bounded) turn and discard queued plugin work before
    // closing the DB or destroying runtime/native bridge targets.
    memberLookups->stop();
    dice::aiwork::Worker::instance().stop();
    deferredReplies.cancel();
    deferredCallbacks->stop();
    licenseLookups->stop();
    jsCallbacks->stop();
    luaCallbacks->stop();
    adapterMgr.stopAll();
    dice::openopq::Runtime::instance().stopAll();
    imageResources->waitForBackground();
    dice::image_resources::setDefault(nullptr);
    if (liveLogs) liveLogs->stop();
    db.close();
    DICE_LOG_SUCCESS_M("系统", "数据保存与服务关闭完成，程序正常退出。");

    return 0;
}

// ── 崩溃诊断：main 整体包裹——未捕获 C++ 异常在此直接拿到 what() 落盘
// （SEH 兜底只有异常码 0xE06D7363，这里可读性最好）。
int main(int argc, char* argv[]) {
#ifndef _WIN32
    // A staged executable must pass its dynamic loader before any replacement.
    // This probe deliberately precedes diagnostics, logging, restore and config.
    if (argc == 2 && std::string(argv[1]) == "--update-probe") {
        std::cout << "Dice!Next " << dice::releaseTag() << '\n';
        return 0;
    }
    const auto originalExecutable = dice::update::posix::executablePath();
    if (const char* descriptor = std::getenv("DICENEXT_MANAGER_LOCK_FD")) {
        try {
            const int fd = std::stoi(descriptor);
            if (fd >= 3 && dice::update::posix::managedLaunch(std::filesystem::current_path()))
                ::fcntl(fd, F_SETFD, FD_CLOEXEC); // Subprocesses must not retain the manager lock.
        } catch (...) {}
    }
#endif
    // Must precede crash diagnostics, logging, backups and config/database initialization.
    if (!dice::startup::prepareCoreLaunch()) return 2;
    try {
        const int result = realMain(argc, argv);
#ifndef _WIN32
        if (result == 0 && g_restartRequested.load()) {
#ifdef __ANDROID__
            // Shared-library process cannot execv itself; the foreground service
            // treats 42 as "kill and let Android restart the service".
            return dice::update::posix::kRestartExitCode;
#else
            if (dice::update::posix::managedLaunch(std::filesystem::current_path()))
                return dice::update::posix::kRestartExitCode;
            // Source-build/direct-core restart: keep PID, CWD and all arguments;
            // full package installation still requires the manager.
            argv[0] = const_cast<char*>(originalExecutable.c_str());
            ::execv(originalExecutable.c_str(), argv);
            std::cerr << "Dice!Next restart failed: " << std::strerror(errno) << '\n';
            return 1;
#endif
        }
#endif
        return result;
    } catch (const std::exception&) {
        const auto detail = dice::describeException(std::current_exception());
        DICE_LOG_CRITICAL("[startup] uncaught exception in main: {}", detail);
        dice::getLogger()->flush();
        dice::crashdiag::reportFatal("uncaught std::exception in main", detail.c_str());
        return 3;
    } catch (...) {
        DICE_LOG_CRITICAL("[startup] uncaught non-standard exception in main");
        dice::getLogger()->flush();
        dice::crashdiag::reportFatal("uncaught non-std exception in main", "?");
        return 3;
    }
}
