#include "config_manager.h"
#include "../common/logger.h"
#include "../common/utils.h"
#include "../common/bot_message.h"
#include "../platform/tray_settings.h"

#include <nlohmann/json.hpp>
#include <fstream>
#include <filesystem>
#include <sstream>
#include <algorithm>
#include <cctype>
#include <set>
#ifdef _WIN32
#include <Windows.h>
#endif

namespace dice {

namespace fs = std::filesystem;

// ─── Built-in defaults ───────────────────────────────────────

static json makeDefaultConfig() {
    return json{
        {"server", {
            {"host", "0.0.0.0"},
            {"port", 18088},
            {"api_key", ""},
            {"db_path", "./data/dice.db"},
            {"log_level", "info"},
            {"mcp", {{"enabled", false}, {"allow_remote", false},
                     {"allowed_hosts", json::array()}, {"allowed_origins", json::array()},
                     {"grants", json::array()}}}
        }},
        {"dice", {
            {"command_prefix", "."},
            {"random_source", "system"},
            {"self_name", ""},                   // strSelfName: 自我介绍场合的名称（空=用登录昵称）
            {"self_call", ""},                   // strSelfCall: 回执自称，{self} 的重定向目标（空=用 self_name）
            {"bot_msg", kDefaultBotMessage},     // .bot 三行固定信息之后的可编辑附加说明
            {"message_format", "traditional"},   // 出站消息表现形式：traditional / standard / visual
            {"qq_sn_banner", "small_red"},       // QQ 官方 .sn 顶部状态样式（含 off）
            {"qq_sn_template", "> {sn}"},       // 自定义 Markdown，{sn_tex} 用于公式内的文字
            {"qq_sn_color", "#E5484D"},         // 「彩色文字」预设的颜色（#RRGGBB）
            {"save_log_images", false},
            {"image_send", {{"mode", "base64"}, {"host", ""}}},
            {"image_host", {{"mode", "qq"}}},
            {"chat_retention_days", 7},
            {"roll_stats_keep_days", 0}, {"performance_keep_days", 30},
            {"chat_persist", false},             // 是否把群聊记录写入 chat.db（启用 AI 的群始终保存）
            {"friend_clean_days", 0},
            {"group_clean_days", 0},
            {"user_record_days", 0},
            {"group_record_days", 0},
            {"group_clear_limit", 20},
            {"max_group_size", 0},
            {"default_coc_rule", 0},             // 没有设置过 COC 房规的窗口使用的规则
            {"blacklist_quit_level", "member"},  // 黑名单退群默认等级: member=任一成员触发 / admin=仅群主级触发
            {"leave_black_qq", false},
            {"listen_group_kick", false},
            {"listen_group_ban", false},
            {"listen_other_dice_kick", false}, {"leave_on_mute", false},
            {"kicked_ban_inviter", false},
            {"banned_ban_inviter", false},
            {"listen_at_when_off", true},
            {"respond_self", false},             // 自响应：用骰娘账号自身消息自控（默认关）
            {"censor", {{"enabled", false}, {"words", json::object()}}}, // 原版敏感词：仅检查指令；无内置词库
            {"user_group", ""},
            {"user_group_enforce", false},
            {"user_group_invite", true},
            {"default_rule", ""},                // 没有切换规则的窗口使用的规则；空 = COC7
            {"expression_mode", "enhanced"},    // enhanced / compatible / original / custom
            {"expression_order", json::array({"dicenext", "onedice", "dicescript"})},
            {"console_start_hidden", true},      // 启动即最小化到托盘（隐藏控制台，退出走托盘）
            {"tray_text", ""},                   // Windows 托盘提示：留空用 Dice!Next，自动追加端口
            {"scoped_overrides", json::object()}, // #17: adapter/account overrides; account > adapter > global
            {"rules", {
                {"coc_enabled", true},
                {"coc_critical_range", 1},
                {"coc_fumble_range", 95},
                {"dnd_enabled", true},
                {"dnd_advantage", false},
                {"fate_enabled", false},
                {"l5r_enabled", false},
                {"default_dice_sides", 100},
                {"custom_rules", json::object()}
            }}
        }},
        {"events", {
            {"friend_policy", "manual"},     // manual/all/keyword/whitelist/group_used/nonblacklist/reject
            {"auto_approve_friend", false},   // 加好友请求自动同意
            {"friend_keyword", ""},           // 仅当验证信息含此关键词才同意（空=不限）
            {"auto_approve_group", false},     // 加群/邀请请求自动同意
            {"group_keyword", ""},            // 仅当验证信息含此关键词才同意（空=不限）
            {"friend_welcome", ""},            // 被加好友后的私聊欢迎语（空=用内置文案）
            {"welcome_min_delay", 0},            // welcome delay 全局最低值（秒）
            {"welcome_min_cooldown", 0}           // welcome cooldown 全局最低值（秒）
        }},
        {"webui", {
            {"password", ""}
        }},
        {"identity_email", {{"enabled", false}, {"host", ""}, {"port", 465}, {"ssl", true},
                            {"user", ""}, {"pass", ""}, {"from", ""}}},
        {"i18n", {
            {"resource_dir", "i18n"},
            {"default_locale", "zh-Hans"}
        }},
        {"adapters", json::array()},
        {"backup", {
            {"auto_enabled", true},
            {"auto_schedule", "interval"},
            {"auto_interval_hours", 24},
            {"auto_daily_time", "04:00"},
            {"auto_keep_days", 7},
            {"auto_selection", {{"config", true}, {"coreDatabase", true}, {"characterCards", true},
                                {"chatHistory", true}, {"gameLogs", true}, {"runtimeLogs", false},
                                {"auditLogs", false}, {"decks", true}, {"rules", true}, {"help", true},
                                {"cardTemplates", true}, {"jsPlugins", true}, {"luaMods", true},
                                {"uploadedAssets", false}, {"resourceImages", false},
                                {"gameLogImages", false}, {"chatMedia", false}, {"openopq", false}}},
            {"auto_last_at", 0}
        }},
        {"update", {
            {"auto_check", true},
            {"check_interval_hours", 6},
            {"auto_action", "notify"},
            {"scheduled_install", false},
            {"install_time", "04:00"},
            {"source", "auto"},
            {"custom_mirror", ""}
        }},
        {"hot_reload", {
            {"enabled", true},
            {"debounce_ms", 500},
            {"watch_paths", json::array({"./config", "./data"})}
        }}
    };
}

static constexpr const char* kRequiredSections[] = {
    "server", "dice", "events", "webui", "i18n", "adapters", "backup", "hot_reload"
};

static bool isSafeSectionName(const std::string& name) {
    return !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) {
        return std::isalnum(c) || c == '_' || c == '-';
    });
}

static fs::path configDirectory(const std::string& configPath) {
    return fs::path(configPath);
}

static bool writeJsonFile(const fs::path& path, const json& value, std::string& error) {
    // Avoid generating a whole directory of notifications for unchanged
    // sections (startup migrations / periodic state saves are common).
    try {
        std::ifstream existing(path, std::ios::binary);
        if (existing && json::parse(existing) == value) return true;
    } catch (...) {}  // An explicit save can repair an invalid file.
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    if (ec) { error = ec.message(); return false; }
    const fs::path temp = path.string() + ".tmp";
    {
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        if (!out) { error = "无法写入 " + path.string(); return false; }
        out << value.dump(2) << '\n';
        if (!out) { error = "写入 " + path.string() + " 失败"; return false; }
    }
#ifdef _WIN32
    if (!MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
    fs::rename(temp, path, ec);
#endif
    if (ec) { error = ec.message(); fs::remove(temp, ec); return false; }
    return true;
}

static bool validateConfig(const json& value, std::string& error) {
    if (!value.is_object()) { error = "配置根节点必须是对象"; return false; }
    const auto server = value.value("server", json::object());
    if (!server.is_object()) { error = "server 配置必须是对象"; return false; }
    const int port = server.value("port", 18088);
    if (port < 1 || port > 65535) { error = "server.port 必须在 1-65535 之间"; return false; }
    if (value.contains("adapters") && !value["adapters"].is_array()) { error = "adapters 配置必须是数组"; return false; }
    for (const char* section : {"dice", "events", "webui", "i18n", "backup", "update", "hot_reload"}) {
        if (value.contains(section) && !value[section].is_object()) { error = std::string(section) + " 配置必须是对象"; return false; }
    }
    if (value.contains("dice") && value["dice"].contains("scoped_overrides")
        && !value["dice"]["scoped_overrides"].is_object()) {
        error = "dice.scoped_overrides 配置必须是对象"; return false;
    }
    if (value.contains("dice") && value["dice"].is_object()) {
        const auto& dice = value["dice"];
        for (const char* key : {"bot_msg", "bot_header"}) {
            if (dice.contains(key) && !dice[key].is_string()) {
                error = std::string("dice.") + key + " 必须是字符串"; return false;
            }
        }
        if (dice.contains("tray_text")) {
            if (!dice["tray_text"].is_string()) { error = "dice.tray_text 必须是字符串"; return false; }
            std::string normalized;
            if (!tray_settings::normalize(dice["tray_text"].get<std::string>(), normalized, error)) return false;
        }
        if (dice.contains("expression_mode")) {
            if (!dice["expression_mode"].is_string()) { error = "dice.expression_mode 必须是字符串"; return false; }
            const std::string mode = dice["expression_mode"].get<std::string>();
            if (mode != "enhanced" && mode != "compatible" && mode != "original" && mode != "custom") {
                error = "dice.expression_mode 不是有效模式"; return false;
            }
        }
        if (dice.contains("expression_order")) {
            if (!dice["expression_order"].is_array()) { error = "dice.expression_order 必须是数组"; return false; }
            std::set<std::string> seen;
            for (const auto& engine : dice["expression_order"]) {
                if (!engine.is_string()) { error = "dice.expression_order 只能包含字符串"; return false; }
                const std::string id = engine.get<std::string>();
                if ((id != "dicenext" && id != "onedice" && id != "dicescript") || !seen.insert(id).second) {
                    error = "dice.expression_order 包含无效或重复的引擎"; return false;
                }
            }
            if (seen.empty()) { error = "dice.expression_order 至少需要一个引擎"; return false; }
        }
    }
    return true;
}

static bool writeSplitConfig(const std::string& configPath, const json& value, std::string& error) {
    const fs::path dir = configDirectory(configPath);
    std::error_code ec;
    fs::create_directories(dir, ec);
    if (ec) { error = ec.message(); return false; }
    for (auto it = value.begin(); it != value.end(); ++it) {
        if (!isSafeSectionName(it.key())) continue;
        if (!writeJsonFile(dir / (it.key() + ".json"), it.value(), error)) return false;
    }
    // v3.0.0 briefly used this file as a split-layout manifest. The config
    // directory is now the only entry point, so remove that obsolete file.
    fs::remove(dir / "default_config.json", ec);
    return true;
}

// 管理 API 密钥不能以空值写出去。main.cpp 启动时只读一次（托管引导和 X-API-Key 校验都用
// 那一份），空值要等下一次热重载才补上——全新安装首次启动拿到的就是空 Key，BDC 托管实例
// 只能靠守护进程重启一次补救。
static void ensureApiKey(json& config) {
    if (!config.contains("server") || !config["server"].is_object()) return;
    if (config["server"].value("api_key", std::string()).empty())
        config["server"]["api_key"] = utils::generateUuidV4();
}

static bool readSplitConfig(const std::string& configPath, json& value, std::string& error) {
    value = makeDefaultConfig();
    const fs::path dir = configDirectory(configPath);
    for (const char* section : kRequiredSections) {
        const std::string name = section;
        std::ifstream in(dir / (name + ".json"), std::ios::binary);
        if (!in) { error = "缺少配置文件：" + name + ".json"; return false; }
        value[name] = json::parse(in);
    }
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) { error = ec.message(); return false; }
        if (!entry.is_regular_file(ec) || entry.path().extension() != ".json") continue;
        const std::string name = entry.path().stem().string();
        if (!ConfigManager::isConfigurationFile(entry.path().filename().string())) continue;
        bool required = false;
        for (const char* section : kRequiredSections) if (name == section) { required = true; break; }
        if (required) continue;
        std::ifstream in(entry.path(), std::ios::binary);
        if (!in) { error = "无法读取配置文件：" + entry.path().filename().string(); return false; }
        value[name] = json::parse(in);
    }
    return true;
}

// A short-lived v3 layout stored all configuration in default_config.json.
// It was never a reliable source of truth: in affected installations it can
// predate settings already persisted in the database.  Treat it as obsolete
// only when no functional split configuration is present.
static bool hasOnlyObsoleteDefaultConfig(const fs::path& dir) {
    std::error_code ec;
    const fs::path legacy = dir / "default_config.json";
    if (!fs::is_regular_file(legacy, ec) || ec) return false;

    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (ec) return false;
        if (!entry.is_regular_file(ec) || ec || entry.path().extension() != ".json") continue;
        const std::string name = entry.path().stem().string();
        if (name != "default_config" && name != "webui_sessions") return false;
    }
    return true;
}

// ─── Constructor ─────────────────────────────────────────────

ConfigManager::ConfigManager(const std::string& configPath)
    : configPath_(configPath)
    , config_(makeDefaultConfig()) {
}

// ─── Lifecycle ───────────────────────────────────────────────

bool ConfigManager::load() {
    std::lock_guard<std::mutex> lock(mutex_);
    return loadLocked();
}

bool ConfigManager::isConfigurationFile(const std::string& relativePath) {
    if (relativePath.find_first_of("/\\") != std::string::npos) return false;
    const fs::path path(relativePath);
    const std::string name = path.stem().string();
    return path.extension() == ".json" && isSafeSectionName(name)
        && name != "webui_sessions" && name != "default_config";
}

bool ConfigManager::loadLocked() {
    createdOnLoad_ = false;
    discardedObsoleteDefaultConfig_ = false;
    try {
        if (!fs::exists(configPath_)) {
            std::string error;
            config_ = makeDefaultConfig();
            ensureApiKey(config_);
            if (!writeSplitConfig(configPath_, config_, error)) {
                DICE_LOG_ERROR("无法创建默认配置：{}；请检查配置目录权限。", error);
                return false;
            }
            createdOnLoad_ = true;
            return true;
        }
        if (!fs::is_directory(configPath_)) {
            DICE_LOG_ERROR("配置路径「{}」必须是目录，当前配置未加载。", configPath_);
            return false;
        }
        const fs::path configDir = configDirectory(configPath_);
        if (hasOnlyObsoleteDefaultConfig(configDir)) {
            std::error_code ec;
            fs::remove(configDir / "default_config.json", ec);
            if (ec) {
                DICE_LOG_WARN("已忽略旧 default_config.json，但清理文件失败：{}", ec.message());
            } else {
                DICE_LOG_WARN("已丢弃旧默认配置，正在从数据库快照恢复拆分配置。");
            }
            discardedObsoleteDefaultConfig_ = true;
            return false;
        }
        json loaded; std::string error;
        if (!readSplitConfig(configPath_, loaded, error) || !validateConfig(loaded, error)) {
            DICE_LOG_ERROR("配置校验失败，本次配置未应用：{}", error);
            return false;
        }
        if (loaded["server"].value("api_key", std::string()).empty()) {
            const std::string currentKey = config_.value("server", json::object()).value("api_key", std::string());
            // A still-empty file must not generate a different effective
            // configuration on every read. Startup/save will persist the key.
            loaded["server"]["api_key"] = currentKey.empty() ? utils::generateUuidV4() : currentKey;
            if (currentKey.empty()) DICE_LOG_INFO("首次运行已生成管理 API 密钥；密钥内容不写入日志。");
        }
        config_ = std::move(loaded);
        return true;
    } catch (const std::exception& e) {
        DICE_LOG_ERROR("配置读取失败：{}", e.what());
        return false;
    }
}

bool ConfigManager::reload() {
    if (writing_->load() > 0) { DICE_LOG_DEBUG("配置正在由本程序写入，跳过重复重载。"); return true; }
    bool ok;
    json snapshot;
    std::function<void(const json&)> snapshotWriter;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const json previous = config_;
        ok = loadLocked();
        if (ok && config_ == previous) {
            DICE_LOG_DEBUG("配置文件内容未变化，跳过重复重载通知。");
            return true;
        }
        if (ok) { snapshot = config_; snapshotWriter = snapshotWriter_; }
    }
    if (ok) {
        DICE_LOG_INFO("配置目录「{}」内容已变更，正在应用新配置。", configPath_);
        // The files on disk are already the source of this reload. Persist only
        // the validated snapshot; writing the same split files here would make
        // the file watcher observe our own write and enter a reload/save loop.
        if (snapshotWriter) {
            try {
                snapshotWriter(snapshot);
            } catch (const std::exception& e) {
                DICE_LOG_ERROR("配置数据库快照保存失败：{}", e.what());
                ok = false;
            }
        }
    }
    if (ok) {
        emitConfigChanged();
    }
    return ok;
}

bool ConfigManager::save() {
    ++(*writing_);  // suppress self-triggered hot reload
    struct WritingScope {
        std::atomic<int>& count;
        ~WritingScope() { --count; }
    } writingScope{*writing_};
    bool ok = false;
    json snapshot;
    std::function<void(const json&)> snapshotWriter;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        try {
            std::string error;
            ensureApiKey(config_);
            if (validateConfig(config_, error) && writeSplitConfig(configPath_, config_, error)) {
                DICE_LOG_DEBUG("配置已保存至「{}」。", configPath_);
                snapshot = config_;
                snapshotWriter = snapshotWriter_;
                ok = true;
            } else {
                DICE_LOG_ERROR("配置保存失败：{}；此次修改可能不会在重启后保留。", error);
            }
        } catch (const std::exception& e) {
            DICE_LOG_ERROR("配置保存失败：{}；此次修改可能不会在重启后保留。", e.what());
        }
    }
    // Logger updates are separate from general reload callbacks: replaying those
    // on every save would reload plugins and could recursively save again.
    if (ok) configureLogger(snapshot);
    if (ok && snapshotWriter) {
        try { snapshotWriter(snapshot); }
        catch (const std::exception& e) { DICE_LOG_ERROR("配置数据库快照保存失败：{}", e.what()); }
    }
    // After a save, semantic equality rejects queued self-notifications.
    // Do not suppress an unrelated external edit for an arbitrary 1.5 seconds.
    return ok;
}

bool ConfigManager::setAndSave(const std::string& key, const json& value) {
    ++(*writing_);
    struct Scope { std::atomic<int>& count; ~Scope() { --count; } } scope{*writing_};
    json snapshot;
    std::function<void(const json&)> writer;
    {
        std::lock_guard lock(mutex_);
        try {
            const auto slash = key.find('/');
            const auto section = key.substr(0, slash);
            if (!isSafeSectionName(section)) return false;
            auto candidate = config_;
            auto* node = &candidate;
            size_t start = 0;
            do {
                const auto end = key.find('/', start);
                const auto part = key.substr(start, end == std::string::npos ? end : end - start);
                if (part.empty()) return false;
                if (!node->is_object() && !node->is_null()) return false;
                node = &(*node)[part];
                if (end == std::string::npos) break;
                start = end + 1;
            } while (true);
            *node = value;
            std::string error;
            if (!validateConfig(candidate, error)) return false;
            // Allocate snapshots/callbacks before the file's commit point.
            snapshot = candidate;
            writer = snapshotWriter_;
            if (!writeJsonFile(configDirectory(configPath_) / (section + ".json"), candidate.at(section), error)) {
                DICE_LOG_ERROR("配置保存失败：{}；未应用此次修改。", error);
                return false;
            }
            config_.swap(candidate);
        } catch (const std::exception& e) {
            DICE_LOG_ERROR("配置保存失败：{}；未应用此次修改。", e.what());
            return false;
        }
    }
    // A failed secondary snapshot must not turn a committed setting into a
    // misleading failed API result (and lose a one-time credential response).
    try { configureLogger(snapshot); }
    catch (const std::exception& e) { DICE_LOG_ERROR("日志设置应用失败：{}", e.what()); }
    if (writer) try { writer(snapshot); }
    catch (const std::exception& e) { DICE_LOG_ERROR("配置数据库快照保存失败：{}", e.what()); }
    return true;
}

bool ConfigManager::restoreSnapshot(const json& snapshot, const json* expected) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (expected && config_ != *expected) return false;
    std::string error;
    if (!validateConfig(snapshot, error)) {
        DICE_LOG_ERROR("配置数据库快照无效，未应用该快照：{}", error);
        return false;
    }
    config_ = snapshot;
    if (config_["server"].value("api_key", std::string()).empty())
        config_["server"]["api_key"] = utils::generateUuidV4();
    return true;
}

std::string ConfigManager::recoveryDatabasePath(const std::string& fallback) const {
    try {
        std::ifstream serverFile(configDirectory(configPath_) / "server.json", std::ios::binary);
        if (!serverFile) return fallback;
        const json server = json::parse(serverFile);
        if (!server.is_object() || !server.contains("db_path") || !server["db_path"].is_string()) return fallback;
        const std::string path = server["db_path"].get<std::string>();
        return path.empty() ? fallback : path;
    } catch (...) {
        return fallback;
    }
}

void ConfigManager::setSnapshotWriter(std::function<void(const json&)> writer) {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshotWriter_ = std::move(writer);
}

void ConfigManager::resetDefault() {
    std::lock_guard<std::mutex> lock(mutex_);
    config_ = makeDefaultConfig();
    DICE_LOG_INFO("配置已恢复默认值，目前尚未写入文件。");
}

// ─── Hot-reload Callbacks ────────────────────────────────────

void ConfigManager::onConfigChanged(ConfigChangeCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    changeCallbacks_.push_back(std::move(callback));
    DICE_LOG_DEBUG("已注册配置变更监听器，当前共 {} 个。", changeCallbacks_.size());
}

void ConfigManager::emitConfigChanged() {
    // Copy callbacks under lock, then invoke outside lock to avoid deadlocks
    std::vector<ConfigChangeCallback> callbacksCopy;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callbacksCopy = changeCallbacks_;
    }

    DICE_LOG_DEBUG("正在通知 {} 个监听器处理配置变更。", callbacksCopy.size());
    for (auto& cb : callbacksCopy) {
        try {
            cb();
        } catch (const std::exception& e) {
            DICE_LOG_ERROR("配置变更监听器执行失败：{}；其他监听器继续处理。", e.what());
        } catch (...) {
            DICE_LOG_EXCEPTION("configuration change callback");
        }
    }
}

bool ConfigManager::erase(const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> parts;
    std::istringstream iss(key);
    std::string part;
    while (std::getline(iss, part, '/'))
        if (!part.empty()) parts.push_back(part);
    if (parts.empty()) return false;

    json* current = &config_;
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        if (!current->is_object() || !current->contains(parts[i])) return false;
        current = &(*current)[parts[i]];
    }
    if (!current->is_object()) return false;
    return current->erase(parts.back()) > 0;
}

// ─── Internal: JSON Path Navigation ──────────────────────────

json* ConfigManager::navigateTo(const std::string& key, bool createMissing) {
    // Split key by "/"
    std::vector<std::string> parts;
    {
        std::istringstream iss(key);
        std::string part;
        while (std::getline(iss, part, '/')) {
            if (!part.empty()) {
                parts.push_back(part);
            }
        }
    }

    if (parts.empty()) return &config_;

    json* current = &config_;
    for (size_t i = 0; i < parts.size(); ++i) {
        const auto& part = parts[i];
        if (current->is_object()) {
            if (current->contains(part)) {
                current = &(*current)[part];
            } else if (createMissing) {
                (*current)[part] = (i == parts.size() - 1) ? json() : json::object();
                current = &(*current)[part];
            } else {
                return nullptr;
            }
        } else {
            return nullptr;
        }
    }

    return current;
}

const json* ConfigManager::navigateTo(const std::string& key) const {
    std::vector<std::string> parts;
    {
        std::istringstream iss(key);
        std::string part;
        while (std::getline(iss, part, '/')) {
            if (!part.empty()) {
                parts.push_back(part);
            }
        }
    }

    if (parts.empty()) return &config_;

    const json* current = &config_;
    for (const auto& part : parts) {
        if (current->is_object() && current->contains(part)) {
            current = &(*current)[part];
        } else {
            return nullptr;
        }
    }

    return current;
}

}  // namespace dice
