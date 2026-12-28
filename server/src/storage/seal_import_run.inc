// Included by seal_import.h: 依次执行各阶段并生成报告。

inline json runImport(Database& db, ConfigManager& cfg, I18n& i18n, ReplyManager& reply, const fs::path& path,
                      CardDeck* deck = nullptr, const Hooks& hooks = {}, const ImportOptions& opts = {}) {
    std::unique_lock<std::mutex> lock(migration_report::importMutex(), std::try_to_lock);
    if (!lock.owns_lock()) return {{"ok", false}, {"complete", false}, {"error", "已有迁移正在执行"}};
    Source source(path);
    if (!source.error.empty()) return {{"ok", false}, {"complete", false}, {"error", source.error}};
    const auto started = std::chrono::steady_clock::now();
    json errors = json::array(), stages = json::array(), details = json::array();
    bool review = false;
    const auto stage = [&](const char* name, auto&& action) {
        const auto begin = std::chrono::steady_clock::now();
        DICE_LOG_INFO("正在导入海豹数据：{}", name);
        ImportResult result;
        json entry{{"name", name}, {"status", "success"}};
        try { action(result); }
        catch (const std::exception& error) {
            errors.push_back({{"stage", name}, {"reason", error.what()}});
            entry["status"] = "failed"; entry["reason"] = error.what();
            DICE_LOG_ERROR("海豹数据导入阶段失败：{}；详情已加入迁移报告", name);
        }
        entry["elapsedMs"] = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - begin).count();
        stages.push_back(entry);
        for (const auto& item : result.details) {
            details.push_back({{"stage", name}, {"name", item.name}, {"status", item.status}, {"reason", item.reason}});
            if (item.status == "failed") errors.push_back({{"stage", name}, {"reason", item.name + "：" + item.reason}});
            if (item.status == "skipped" || item.status == "preserved") review = true;
        }
        return result;
    };

    Context ctx{db, cfg, opts, hooks, {}, {}, {}, json::object()};
    std::unique_ptr<Table> data, logs;
    stage("读取资料库", [&](ImportResult& result) {
        if (const auto file = source.database("data.db"); !file.empty()) {
            data = std::make_unique<Table>(file);
            if (data->columns("attrs").empty() && !data->columns("attrs_group_user").empty()) {
                data.reset();
                throw std::runtime_error("资料库是 1.5 以前的格式；请先用新版海豹启动一次完成升级，再导入");
            }
            readGroups(ctx, *data);
        } else legacyResourceDetail(result, "data.db", "skipped", "没有找到资料库，人物卡与群设置未导入");
        if (const auto file = source.database("data-logs.db"); !file.empty()) logs = std::make_unique<Table>(file);
    });
    ConfigCounts config;
    stage("设置", [&](ImportResult& result) { config = importConfig(ctx, source.dice, result); });
    const auto serve = fs::exists(source.dice / "serve.yaml") ? readFile(source.dice / "serve.yaml") : std::string();
    std::set<std::string> disabledScripts;
    bool censorEnabled = false;
    try {
        const auto root = YAML::Load(serve);
        if (root.IsMap()) {
            censorEnabled = scalar(root, "enableCensor") == "true";
            if (root["disabledJsScripts"] && root["disabledJsScripts"].IsMap())
                for (const auto& item : root["disabledJsScripts"]) if (item.second.IsScalar() && item.second.Scalar() == "true") disabledScripts.insert(item.first.Scalar());
        }
    } catch (const YAML::Exception&) {}   // 「设置」阶段已报告

    std::vector<Package> packages;
    const auto packed = stage("扩展包", [&](ImportResult& result) { packages = openPackages(source, result); });
    const auto images = stage("图片", [&](ImportResult& result) { result = importImages(source.data, opts); });
    const auto plugins = stage("JS 插件", [&](ImportResult& result) {
        importScripts(ctx, source.dice, source.dice / "scripts", "", disabledScripts, result);
        for (const auto& package : packages) importScripts(ctx, package.directory, package.directory / "scripts", safeName(package.id) + "-", {}, result);
    });
    int pluginData = 0;
    stage("插件数据", [&](ImportResult& result) { pluginData = importPluginData(ctx, source.dice, result); });

    CardCounts cards;
    GroupCounts groups;
    int blacklist = 0;
    LogCounts logCounts;
    if (data) {
        stage("人物卡", [&](ImportResult& result) { cards = importCards(ctx, *data, result); });
        stage("变量与快捷指令", [&](ImportResult& result) { importVariables(ctx, *data, cards, result); });
        stage("群与成员", [&](ImportResult& result) { groups = importGroups(ctx, *data, config.defaultCocRule, result); });
        stage("名单", [&](ImportResult& result) { blacklist = importBans(ctx, *data, result); });
    }
    if (logs) stage("跑团日志", [&](ImportResult& result) { logCounts = importLogs(ctx, *logs, result); });

    int orphans = 0, texts = 0, censorWords = 0, help = 0;
    json customTexts = json::array();
    stage("自定义文案", [&](ImportResult&) { texts = importTexts(ctx, i18n, source.dice, orphans, customTexts); });
    ReplyCounts replies;
    stage("自定义回复", [&](ImportResult& result) {
        Notes notes;
        auto items = readReplies(source.dice, source.dice / "extensions" / "reply", notes);
        for (const auto& package : packages) for (auto& item : readReplies(package.directory, package.directory / "reply", notes)) items.push_back(std::move(item));
        notes.flush(result);
        replies = importReplies(ctx, reply, std::move(items), config.repliesEnabled, result);
    });
    const auto decks = stage("牌堆", [&](ImportResult& result) {
        importDeckDirectory(source.data, source.data / "decks", "", source, opts, result);
        for (const auto& package : packages) importDeckDirectory(package.directory, package.directory / "decks", safeName(package.id) + "-", source, opts, result);
    });
    if (deck && decks.success > 0) stage("重新读取牌堆", [&](ImportResult&) { deck->reload({"decks", "data/decks"}); });
    stage("帮助文档", [&](ImportResult& result) {
        help = importHelpDirectory(source.data, source.data / "helpdoc", "", opts, result);
        for (const auto& package : packages) help += importHelpDirectory(package.directory, package.directory / "helpdoc", safeName(package.id) + "-", opts, result);
    });
    stage("敏感词", [&](ImportResult& result) { censorWords = importCensor(cfg, source.data, censorEnabled, result); });
    const auto rules = stage("规则模板", [&](ImportResult& result) {
        importTemplates(source.dice, source.dice / "data" / "game-templates", opts, result);
        for (const auto& package : packages) importTemplates(package.directory, package.directory / "templates", opts, result);
    });
    stage("姓名表", [&](ImportResult& result) {
        // 与海豹附带的姓名表相同就不必提醒。
        eachFile(source.data, source.data / "names", result, [&](const fs::path& file, const std::string& label) {
            if (res::utf8(file.filename()).front() != '~' && res::lowerExtension(file) == ".xlsx" && file.filename() != "names.xlsx" && file.filename() != "names-dnd.xlsx")
                legacyResourceDetail(result, label, "preserved", "DiceNext 的随机姓名使用牌堆，姓名表未导入");
        });
    });

    for (const auto& item : customTexts) if (item.value("status", "") != "active") review = true;
    const bool ok = errors.empty();
    const json empty = ImportResult{}.toJSON();
    json report = {{"source", "seal"}, {"ok", ok}, {"complete", ok && !review}, {"partial", !ok || review},
        {"cards", cards.cards}, {"cardUsers", cards.users}, {"profiles", groups.profiles}, {"blacklist", blacklist},
        {"help", help}, {"msgs", texts}, {"orphans", orphans}, {"masters", config.masters}, {"consoleSettings", config.settings},
        {"links", 0}, {"notices", config.notices}, {"censorWords", censorWords}, {"schedules", 0},
        {"replies", replies.rules + replies.scripted}, {"scriptedReplies", replies.scripted},
        {"variables", cards.variables}, {"shortcuts", cards.shortcuts}, {"pluginData", pluginData},
        {"decks", decks.toJSON()}, {"mods", empty}, {"plugins", plugins.toJSON()}, {"packages", packed.toJSON()},
        {"rules", rules.toJSON()}, {"images", images.toJSON()},
        {"assets", {{"files", images.toJSON()}, {"preservedOnly", json::array()}, {"unsupported", json::array()}}},
        {"chatGroups", groups.groups}, {"chatSettings", groups.settings}, {"sessions", 0},
        {"logs", logCounts.logs}, {"logMessages", logCounts.messages}, {"sessionConfirmations", json::array()},
        {"customTextDetails", customTexts}, {"diagnostics", details}, {"errors", errors}, {"stages", stages},
        {"targetPlatform", opts.targetPlatform}, {"targetAdapterId", opts.targetAdapterId}, {"backupPath", opts.beforeImportBackup},
        {"elapsedMs", std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count()},
        {"reloadRequired", false}};
    try { migration_report::save(report); }
    catch (const std::exception& error) {
        report["ok"] = false; report["complete"] = false; report["partial"] = true;
        report["errors"].push_back({{"stage", "保存报告"}, {"reason", error.what()}});
    }
    DICE_LOG_INFO("海豹数据导入结束：人物卡 {}，回复 {}，日志 {}；错误 {}，{}", cards.cards, replies.rules + replies.scripted, logCounts.logs,
        report["errors"].size(), report.value("complete", false) ? "完整完成" : "请查看报告中的待确认项");
    return report;
}
