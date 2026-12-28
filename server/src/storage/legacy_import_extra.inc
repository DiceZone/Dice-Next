// Included inside legacy_import_v2.h (namespace dice::legacyv2): 旧版里有对应去处、
// 但不能逐条套进新版同名设置的数据——定时任务、敏感词文件、限制条件较复杂的回复、
// 人物卡模板、本骰记录的群黑名单。

// ── console.yaml 的 clock / Console.xml 的 <clock> → 定时任务 ─────────
inline std::vector<std::pair<std::string, std::string>> readLegacyClocks(const fs::path& confDir) {
    std::vector<std::pair<std::string, std::string>> clocks;   // {任务名, 时刻}
    const auto yamlPath = confDir / "console.yaml";
    if (fs::is_regular_file(yamlPath)) {
        const auto document = YAML::Load(readFile(yamlPath));
        if (document.IsMap() && document["clock"] && document["clock"].IsSequence())
            for (const auto& item : document["clock"])
                if (item.IsMap() && item["moment"] && item["task"])
                    clocks.emplace_back(item["task"].as<std::string>(), item["moment"].as<std::string>());
        return clocks;
    }
    auto xmlPath = confDir / "Console.xml";
    if (!fs::exists(xmlPath)) xmlPath = confDir / "console.xml";
    if (!fs::is_regular_file(xmlPath)) return clocks;
    const auto body = readFile(xmlPath);
    const auto begin = body.find("<clock>"), end = body.find("</clock>");
    if (begin == std::string::npos || end == std::string::npos || end < begin) return clocks;
    // <clock><clear>11:45</clear><on>8:00</on></clock>
    for (size_t pos = begin + 7; (pos = body.find('<', pos)) != std::string::npos && pos < end;) {
        const auto close = body.find('>', pos);
        if (close == std::string::npos || body[pos + 1] == '/') { pos = close == std::string::npos ? end : close; continue; }
        const auto name = body.substr(pos + 1, close - pos - 1);
        const auto stop = body.find("</" + name + ">", close);
        if (stop == std::string::npos || stop > end) break;
        clocks.emplace_back(name, trimConsoleScalar(body.substr(close + 1, stop - close - 1)));
        pos = stop + name.size() + 3;
    }
    return clocks;
}

inline int importClocks(Database& db, const fs::path& confDir, const ImportOptions& opts = {}, ImportResult* diagnostics = nullptr) {
    auto* st = db.getStorage(); if (!st) throw std::runtime_error("定时任务数据库不可用");
    int imported = 0;
    for (const auto& [task, moment] : readLegacyClocks(confDir)) {
        const auto name = "console/clock/" + task + " " + moment;
        auto note = [&](const char* status, const std::string& reason) {
            if (diagnostics) legacyResourceDetail(*diagnostics, name, status, reason);
        };
        const auto time = legacy_clock::normalizeDailyTime(moment);
        if (!time) { note("skipped", "时刻无效：" + moment); continue; }
        if (task == "save") { note("ignored", "新版的数据随改随存，不需要定时保存"); continue; }
        if (task == "clear") { note("ignored", "新版按「用户记录保留天数」「群记录保留天数」自动清理"); continue; }
        ScheduledTaskRow row;
        row.platform = opts.targetPlatform; row.adapterId = opts.targetAdapterId;
        row.cronTime = *time; row.enabled = 1; row.createdAt = utils::nowIso8601();
        row.targetType = "private"; row.targetId = "global";
        if (task == "on") { row.name = "定时开启"; row.action = "unsilence"; }
        else if (task == "off") { row.name = "定时关闭"; row.action = "silence"; }
        else { row.name = "Lua: " + task; row.action = "lua"; row.content = task; row.targetId = "lua"; }
        bool exists = false;
        for (const auto& old : st->get_all<ScheduledTaskRow>())
            if (old.action == row.action && old.content == row.content && old.cronTime == row.cronTime) exists = true;
        if (exists) { note("success", "相同的定时任务已存在"); continue; }
        const auto now = std::time(nullptr);
        if (*time <= utils::formatTimeInTimezone(now, "%H:%M")) row.lastRun = utils::formatTimeInTimezone(now, "%Y-%m-%d");
        st->insert(row); ++imported;
        note("success", "每天 " + *time + (row.action == "lua" ? "，调用 Lua 任务「" + task + "」，需要对应的插件已启用" : ""));
    }
    return imported;
}

// ── conf/censor/**：每行一个词，#等级 换级，#UTF8 声明编码，遇空行结束 ──────
inline int importCensorFiles(ConfigManager& cfg, const fs::path& confDir, ImportResult* diagnostics = nullptr) {
    const auto directory = confDir / "censor";
    if (!fs::is_directory(directory)) return 0;
    json current = cfg.get<json>("dice/censor", json{{"enabled", false}, {"words", json::object()}});
    if (!current.is_object()) current = json::object();
    if (!current.contains("words") || !current["words"].is_object()) current["words"] = json::object();
    auto& words = current["words"];
    static const std::map<std::string, int> levels{{"Ignore", 0}, {"Notice", 1}, {"Caution", 2}, {"Warning", 3}, {"Danger", 4}, {"Critical", 5}};
    int imported = 0, overflow = 0;
    migration_resources::walk(confDir, directory, [&](const fs::path& path) {
        const auto name = "conf/censor/" + migration_resources::utf8(path.lexically_relative(directory));
        if (path.filename().u8string().starts_with(u8".")) return;
        std::istringstream lines(readFile(path));
        std::string line; bool utf8 = false; int level = 3, count = 0;
        while (std::getline(lines, line)) {
            if (line.rfind("\xEF\xBB\xBF", 0) == 0) { line.erase(0, 3); utf8 = true; }
            while (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) break;
            if (line.front() == '#') {
                const auto tag = line.substr(1);
                if (const auto it = levels.find(tag); it != levels.end()) level = it->second;
                else if (tag == "UTF8") utf8 = true;
                continue;
            }
            std::string word = line;
            // 没有声明编码的词库按旧版用 GBK 读；实际存成 UTF-8 的也认得出来。
            if (!utf8 && !migration_resources::validUtf8(line)) word = legacy2::gbkToUtf8(line);
            if (!censor::validRuleWord(word) || words.contains(word)) continue;
            if (words.size() >= 5000) { ++overflow; continue; }
            words[word] = censor::clampLevel(level); ++count;
        }
        imported += count;
        if (diagnostics) legacyResourceDetail(*diagnostics, name, "success", "导入 " + std::to_string(count) + " 个词");
    }, [&](const auto& path, const auto& reason) {
        if (diagnostics) legacyResourceDetail(*diagnostics, migration_resources::utf8(path.lexically_relative(confDir)), "failed", reason);
        else throw std::runtime_error(reason);
    });
    if (overflow && diagnostics) legacyResourceDetail(*diagnostics, "conf/censor", "skipped",
        "敏感词最多 5000 条，另有 " + std::to_string(overflow) + " 条未导入");
    if (imported) {
        current["enabled"] = true;
        cfg.set("dice/censor", current);
        if (!cfg.save()) throw std::runtime_error("无法保存敏感词配置");
    }
    return imported;
}

// ── 带 Lua 代码、共享计数、变量条件等限制的回复 → data/mod 下的 Lua 模组 ─────
// 模组回复支持原版全部限制条件，也能直接跑 Lua，行为与旧版一致。
inline constexpr const char* kReplyModuleName = "legacy-custom-reply";

inline std::string luaQuoted(const std::string& text) {
    std::string out = "\"";
    for (const unsigned char c : text) {
        if (c == '\\' || c == '"') { out += '\\'; out += static_cast<char>(c); }
        else if (c == '\n') out += "\\n";
        else if (c < 0x20 || c == 0x7f) { char buffer[8]; std::snprintf(buffer, sizeof(buffer), "\\%03u", static_cast<unsigned>(c)); out += buffer; }
        else out += static_cast<char>(c);
    }
    return out + "\"";
}

/// 生成一条 msg_reply 声明；不适合放进模组时返回空，并写明原因。
inline std::string replyModuleSource(const std::string& key, const json& source, std::string& reason) {
    const auto echo = reply_import_safety::lowerAscii(source.value("echo", std::string("Text")));
    if (echo != "text" && echo != "deck" && echo != "lua") {
        reason = "JavaScript 与 Python 代码回复没有对应的运行环境"; return {};
    }
    std::string type = "reply";
    if (source.contains("type") && source["type"].is_string()) type = reply_import_safety::lowerAscii(source["type"].get<std::string>());
    if (type != "reply" && type != "order") { reason = "回复类型无法识别：" + type; return {}; }
    json limits = source.contains("limit") ? source["limit"] : json();
    if (limits.is_string() && reply_import_safety::trim(limits.get<std::string>()).empty()) limits = json();
    legacy_mod::Limits parsed; std::string error;
    if (!limits.is_null() && (!limits.is_string() || !legacy_mod::parseStringLimits(limits.get<std::string>(), parsed, error))) {
        reason = error.empty() ? "触发限制无法识别" : error; return {};
    }
    // 匹配条件沿用文本回复的换算规则，另给一个占位答案避免被判为空回复。
    json probe = source; probe.erase("limit"); probe.erase("type"); probe["echo"] = "Text"; probe["answer"] = "x";
    std::vector<std::string> issues;
    const auto rule = reply_import_safety::convert(key, probe, issues);
    if (!issues.empty()) { reason = issues.front(); return {}; }
    std::map<std::string, std::string> words;
    for (const auto& condition : rule.conditions) {
        const char* kind = condition.type == MatchType::kPrefix ? "prefix" : condition.type == MatchType::kSearch ? "search"
            : condition.type == MatchType::kRegex ? "regex" : "match";
        words[kind] += luaQuoted(condition.content) + ", ";
    }
    std::string action;
    const auto answer = source.value("answer", json());
    if (echo == "lua") {
        if (!answer.is_string() || reply_import_safety::trim(answer.get<std::string>()).empty()) { reason = "Lua 代码为空"; return {}; }
        const auto code = reply_import_safety::trim(answer.get<std::string>());
        const bool script = code.size() <= 128 && std::all_of(code.begin(), code.end(), [](unsigned char c) {
            return c >= 0x80 || std::isalnum(c) || c == '_' || c == '.' || c == '-' || c == '/'; });
        // 只写了一个名字的，是调用某个模组脚本；其余是代码本身。
        action = script ? "{lua = " + luaQuoted(code) + "}" : "function(msg)\n" + code + "\nend";
    } else {
        std::vector<std::string> answers;
        if (answer.is_string()) answers.push_back(answer.get<std::string>());
        else if (answer.is_array()) for (const auto& item : answer) {
            if (!item.is_string()) { reason = "回复内容不是文字"; return {}; }
            answers.push_back(item.get<std::string>());
        }
        if (answers.empty()) { reason = "回复内容为空"; return {}; }
        if (echo == "text") action = luaQuoted(answers.front());
        else { action = "{"; for (const auto& item : answers) action += luaQuoted(item) + ", "; action += "}"; }
    }
    std::string out = "msg_reply[" + luaQuoted(key) + "] = {\n    type = " + luaQuoted(type) + ",\n    keyword = {";
    for (const auto& [kind, list] : words) out += kind + " = {" + list + "}, ";
    out += "},\n";
    if (limits.is_string()) out += "    limit = " + luaQuoted(limits.get<std::string>()) + ",\n";
    return out + "    echo = " + action + ",\n}\n";
}

inline ImportResult importReplyModule(const json& replies, const ImportOptions& opts = {}) {
    ImportResult result;
    if (!replies.is_object() || replies.empty()) return result;
    const auto directory = fs::path("data/mod") / kReplyModuleName;
    int written = 0;
    for (const auto& [key, source] : replies.items()) {
        std::string reason;
        const auto body = replyModuleSource(key, source, reason);
        const auto name = "自定义回复/" + key;
        if (body.empty()) { legacyResourceDetail(result, name, "preserved", reason + "；原稿已保留在旧配置文件中"); continue; }
        // 一条回复一个文件：代码写错的只影响它自己。
        const auto target = directory / "reply" / (migration_resources::hash(key) + ".lua");
        if (fs::exists(target)) {
            if (readFile(target) == body) { legacyResourceDetail(result, name, "success", "相同的回复已存在"); continue; }
            if (!opts.overwrite) { legacyResourceDetail(result, name, "skipped", "保留已有回复；未授权覆盖"); continue; }
        }
        const auto error = migration_resources::writeFile(target, body);
        legacyResourceDetail(result, name, error.empty() ? "success" : "failed",
            error.empty() ? "放入 Lua 模组「旧版自定义回复」，保留原有的代码与触发限制" : error);
        if (error.empty()) ++written;
    }
    if (written && !fs::exists(directory / "descriptor.json")) {
        const json descriptor{{"mod", kReplyModuleName}, {"title", "旧版自定义回复"}, {"ver", "1.0.0"},
            {"brief", "从旧版 Dice! 导入的自定义回复，包含 Lua 代码或自定义回复页没有的触发限制。"}};
        const auto error = migration_resources::writeFile(directory / "descriptor.json", descriptor.dump(2));
        if (!error.empty()) legacyResourceDetail(result, kReplyModuleName, "failed", error);
    }
    return result;
}

// ── CardTemp/ → data/mod 下的模型文件（<model> 格式）──────────────────
inline constexpr const char* kCardModuleName = "legacy-card-templates";

/// 能按 <model><property> 读出属性的模板才算可用；更早的 .Dxml 不是这种格式。
inline bool cardTemplateReadable(const std::string& text) {
    const auto document = legacy_model::parse(text);
    return document.valid && !document.properties.empty();
}

inline ImportResult importCardTemplates(const fs::path& root, const ImportOptions& opts = {}) {
    ImportResult result;
    const auto source = root / "CardTemp";
    if (!fs::is_directory(source)) return result;
    const auto directory = fs::path("data/mod") / kCardModuleName;
    bool written = false;
    migration_resources::walk(root, source, [&](const fs::path& path) {
        const auto relative = path.lexically_relative(source);
        const auto name = "CardTemp/" + migration_resources::utf8(relative);
        auto text = readFile(path);
        if (!migration_resources::validUtf8(text)) text = legacy2::gbkToUtf8(text);
        if (!cardTemplateReadable(text)) {
            legacyResourceDetail(result, name, "preserved", "不是 <model> 格式的人物卡模板，未能识别；原文件已保留"); return;
        }
        auto target = directory / "model" / relative; target.replace_extension(".xml");
        if (fs::exists(target) && !opts.overwrite) {
            legacyResourceDetail(result, name, readFile(target) == text ? "success" : "skipped",
                readFile(target) == text ? "相同的模板已存在" : "保留已有模板；未授权覆盖"); return;
        }
        const auto error = migration_resources::writeFile(target, text);
        legacyResourceDetail(result, name, error.empty() ? "success" : "failed", error);
        written = written || error.empty();
    }, [&](const auto& path, const auto& error) {
        legacyResourceDetail(result, migration_resources::utf8(path.lexically_relative(root)), "failed", error);
    });
    if (written && !fs::exists(directory / "descriptor.json")) {
        const json descriptor{{"mod", kCardModuleName}, {"title", "旧版人物卡模板"}, {"ver", "1.0.0"},
            {"brief", "从旧版 Dice! 的 CardTemp 文件夹导入的人物卡模板。"}};
        const auto error = migration_resources::writeFile(directory / "descriptor.json", descriptor.dump(2));
        if (!error.empty()) legacyResourceDetail(result, kCardModuleName, "failed", error);
    }
    return result;
}

// ── 没有对应设置的 Console 开关：写明去向，不再悄悄丢弃 ────────────────
inline void reportUnmappedConsoleSettings(const std::map<std::string, int>& legacy, ImportResult* diagnostics) {
    if (!diagnostics) return;
    static const std::map<std::string, std::string> reasons = {
        {"AutoSaveInterval", "新版的数据随改随存"}, {"AutoClearBlack", "黑名单成员所在群的处理由「检测到黑名单成员时自动退群」设置决定"},
        {"ListenSpam", "新版没有刷屏警告；可为自定义回复与插件指令设置冷却"},
        {"DisableStrangerChat", "新版没有「不理会非好友私聊」的开关"},
        {"SystemAlarmCPU", "新版没有资源占用警报，占用情况见「性能」页面"}, {"SystemAlarmRAM", "新版没有资源占用警报，占用情况见「性能」页面"},
        {"SystemAlarmDisk", "新版没有资源占用警报，占用情况见「性能」页面"},
        {"SendIntervalIdle", "发送间隔由新版的发送队列决定"}, {"SendIntervalBusy", "发送间隔由新版的发送队列决定"},
        {"CloudBlackShare", "旧云端黑名单已停止服务"}, {"BelieveDiceList", "旧云端黑名单已停止服务"}, {"CloudVisible", "旧云端服务已停止"},
        {"ListenChannelEcho", "新版不区分频道自身消息"}, {"EnablePython", "新版没有 Python 插件环境"},
        {"EnableWebUI", "新版的网页后台单独设置"}, {"WebUIAllowInternetAccess", "新版的网页后台单独设置"}, {"WebUIPort", "新版的网页后台单独设置"},
        {"DebugMode", "日志级别在新版的日志设置里调整"}};
    for (const auto& [key, reason] : reasons)
        if (legacy.count(key)) legacyResourceDetail(*diagnostics, "console/" + key, "ignored", reason);
}

// ── 谁算「本骰」、谁可以免黑 ───────────────────────────────────────────
inline std::map<std::string, int> readConsoleSettings(const fs::path& confDir) {
    const auto yamlPath = confDir / "console.yaml";
    if (fs::is_regular_file(yamlPath)) return parseConsoleSettings(readFile(yamlPath), false);
    for (const auto* name : {"Console.xml", "console.xml"})
        if (fs::is_regular_file(confDir / name)) return parseConsoleSettings(readFile(confDir / name), true);
    return {};
}

/// 旧版在自己记下的不良记录里署名骰娘 QQ 与骰主 QQ；数据文件夹名就是 Dice<骰娘QQ>。
inline std::set<std::string> legacyIdentities(const fs::path& root, const fs::path& confDir) {
    std::set<std::string> ids;
    const auto digits = [](const std::string& text) {
        return text.size() >= 5 && text.size() <= 20 && std::all_of(text.begin(), text.end(), [](unsigned char c) { return c >= '0' && c <= '9'; });
    };
    const auto folder = migration_resources::utf8(fs::absolute(root).lexically_normal().filename());
    if (folder.rfind("Dice", 0) == 0 && digits(folder.substr(4))) ids.insert(folder.substr(4));
    const auto yamlPath = confDir / "console.yaml";
    std::string master;
    if (fs::is_regular_file(yamlPath)) {
        const auto document = YAML::Load(readFile(yamlPath));
        if (document.IsMap() && document["master"] && document["master"].IsScalar()) master = document["master"].as<std::string>();
    } else for (const auto* name : {"Console.xml", "console.xml"}) {
        const auto body = readFile(confDir / name);
        const auto begin = body.find("<master>"), end = body.find("</master>");
        if (begin != std::string::npos && end != std::string::npos && end > begin) { master = body.substr(begin + 8, end - begin - 8); break; }
    }
    master = trimConsoleScalar(master);
    if (digits(master)) ids.insert(master);
    return ids;
}

inline BlacklistExemptions blacklistExemptions(Database& db, const ImportOptions& opts) {
    BlacklistExemptions out;
    auto* st = db.getStorage(); if (!st) return out;
    for (const auto& row : st->get_all<PlayerProfileRow>(orm::where(orm::c(&PlayerProfileRow::platform) == opts.targetPlatform
            and orm::c(&PlayerProfileRow::trustLevel) > 1))) out.users.insert(row.userId);
    for (const auto& row : st->get_all<GroupSettingRow>(orm::where(orm::c(&GroupSettingRow::key) == std::string("banExempt"))))
        if (row.value == "1") out.groups.insert(row.groupId);
    for (const auto& row : st->get_all<GroupAccountSettingRow>(orm::where(orm::c(&GroupAccountSettingRow::key) == std::string("banExempt"))))
        if (row.value == "1") out.groups.insert(row.groupId);
    return out;
}
