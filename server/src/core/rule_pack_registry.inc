// 规则注册表：已安装的规则文件、规则包与 JS 规则模板。由 command_router.h 在类内引用。

/// 去掉 .disabled 后缀，得到逻辑文件名（coc7.json.disabled → coc7.json）。
static std::string ruleBaseFile(const std::string& file) {
    const std::string sfx = ".disabled";
    if (file.size() > sfx.size() && file.substr(file.size() - sfx.size()) == sfx)
        return file.substr(0, file.size() - sfx.size());
    return file;
}
/// 内置规则（随包发行、不可删，但可停用）。数据迁移后内置也住 data/rules，故按文件名判定。
static bool isBuiltinRulePack(const std::string& file) {
    std::string f = ruleBaseFile(file);
    return f == "coc7.json" || f == "dnd.json" || f == "coc7r.json";
}

/// 一个规则文件的元数据，供面板列表和 coc7r 等内置机制使用。
struct RulePack {
    std::string name, fullName, version, file, dir, author, description;
    std::string mechanics; // 内置机制；只作用于切换到它的群。
    // 非空表示该规则文件由一个 bundle 统一管理，WebUI 不应把它当独立规则重复展示或编辑。
    std::string ownerBundle, ownerBundleFolder;
    std::vector<std::string> setKeys;
    int diceSides = 0, aliasGroups = 0, computedCount = 0, manualCount = 0, attributeCount = 0;
    bool enabled = true;     // 文件 .json=启用 / .json.disabled=停用
    bool customCheck = false;
    std::vector<std::string> disableCmds;            // 屏蔽的指令（小写）
    std::map<std::string, std::string> cmdAlias;     // 指令别名：输入词→目标指令（.检定→ra）
    std::map<std::string, std::string> customCmds;   // 自定义指令：指令名→模板
    std::map<std::string, std::string> helpEntries;  // 帮助：主题→文本（help 块 + 各指令的说明）
    std::shared_ptr<const json> source;              // 文件原文
};
static std::vector<RulePack>& rulePacks() { static std::vector<RulePack> v; return v; }

// ── 规则包 bundle = data/rulepacks/<名>/ ─────────────────────
//   pack.json: {name, version, author, description, setKeys:[..]}
//   rules/*.json   → 规则文件
//   helpdoc/*.json → 帮助速查（loadHelpDocs 扫描，标 "<包>/<mod>"）
//   decks/         → 牌堆    card-templates/*.json → .pc build 模板
//   lua/  js/      → 插件（按群激活 gating，建在「插件分群启停」之上）
// 整体装卸：删/停用 = 删/改名包目录；目录名带 .disabled 后缀=停用。
struct RulePackBundle {
    std::string name, version, author, description, dir, folder;
    std::vector<std::string> setKeys;     // 激活键（.set <key>）
    std::vector<std::string> pluginIds;   // 本包拥有的插件 id（"js:.."/"lua:.."），按群激活用
    std::vector<std::string> ruleNames, helpdocFiles, luaNames, jsNames, deckFiles, cardFiles;
    int ruleFiles = 0, cmdCount = 0, helpdocEntries = 0, luaMods = 0, jsPlugins = 0;
    bool enabled = true;
};
static std::vector<RulePackBundle>& rulePackBundles() { static std::vector<RulePackBundle> v; return v; }

/// 能用 .set 切换的一套规则（继承与合并之后）。
struct RuleEntry {
    std::shared_ptr<const rule_pack::Rule> rule;
    std::shared_ptr<const json> pack;   // 展开继承之前的内容
    std::string bundle, plugin;   // 所属规则包目录、登记它的 JS 插件文件
};
static std::vector<RuleEntry>& ruleEntries() { static std::vector<RuleEntry> v; return v; }
/// 每次重新加载加一，供按需缓存（规则书、本群自订）判断是否过期。
static std::atomic<unsigned>& ruleGeneration() { static std::atomic<unsigned> n{0}; return n; }

/// 按名称或切换关键字查规则。调用者须持有 rulesLock()。
static const RuleEntry* findRuleUnlocked(const std::string& nameOrKey) {
    const std::string wanted = toLower(nameOrKey);
    if (wanted.empty()) return nullptr;
    const auto matches = [&](const std::string& each) { return toLower(each) == wanted; };
    for (const auto& entry : ruleEntries()) if (std::any_of(entry.rule->keys.begin(), entry.rule->keys.end(), matches)) return &entry;
    for (const auto& entry : ruleEntries()) if (matches(entry.rule->name)) return &entry;
    return nullptr;
}
static std::optional<RuleEntry> findRule(const std::string& nameOrKey) {
    std::shared_lock<std::shared_mutex> lock(rulesLock());
    const auto* entry = findRuleUnlocked(nameOrKey);
    return entry ? std::optional<RuleEntry>(*entry) : std::nullopt;
}
static rule_pack::Rule parseRule(const json& pack) { return rule_pack::parse(pack, CharacterCardStore::canonicalGlobal); }
/// 解析一份 JSON，按已安装的规则展开继承。调用者须持有 rulesLock()，或处于单线程启动期。
static json resolveRuleUnlocked(const json& pack) {
    return rule_pack::resolve(pack, [](const std::string& name) -> const json* {
        for (const auto& rp : rulePacks())
            if (rp.enabled && rp.source && (toLower(rp.name) == name || std::any_of(rp.setKeys.begin(), rp.setKeys.end(),
                    [&](const std::string& key) { return toLower(key) == name; }))) return rp.source.get();
        return nullptr;
    });
}

/// seal.gameSystem 模板：插件文件名与原文（main.cpp 从 jsMod 注入）。
static std::vector<std::pair<std::string, std::string>>& jsGameSystemTemplates() {
    static std::vector<std::pair<std::string, std::string>> v; return v;
}
/// jsMod 重载后重新同步 gameSystem 属性模板（重设原文 + 重扫 model.xml/JS 别名衍生）。
static void reloadJsGameSystems(std::vector<std::pair<std::string, std::string>> tpls) {
    LogOperation operation(DICE_LOG_SOURCE, "rules", "sync_js_templates");
    std::unique_lock<std::shared_mutex> lk(rulesLock());
    operation.phase("rules_lock_acquired");
    jsGameSystemTemplates() = std::move(tpls);
    loadModelTemplates();
    operation.detail("templates=" + std::to_string(jsGameSystemTemplates().size()));
}
/// 内置规则已经使用的名称。带切换关键字的规则不能在没有切换到它的群里改变这些名称。
static bool builtinAttributeName(const std::string& name) {
    static const std::set<std::string> names = [] {
        std::set<std::string> out;
        for (const auto& [skill, unused] : builtinSkillDefaults()) out.insert(toLower(skill));
        for (const auto& [attr, unused] : builtinDerived()) out.insert(toLower(attr));
        return out;
    }();
    return names.count(toLower(name)) || CharacterCardStore::builtinName(name);
}
/// 没有切换关键字的规则对所有群生效，覆盖内置的名称。返回登记的同义词数。
static int registerRuleGlobally(const rule_pack::Rule& rule) {
    int count = 0;
    for (const auto& [name, canonical] : rule.alias)
        if (name != toLower(canonical)) { CharacterCardStore::registerAlias(name, canonical); ++count; }
    for (const auto& [name, formula] : rule.maxima) computedRegistry()[CharacterCardStore::canonicalGlobal(name)] = formula;
    for (const auto& [name, value] : rule.defaults) defaultsRegistry()[CharacterCardStore::canonicalGlobal(name)] = value;
    for (const auto& [name, formula] : rule.derived) rulePackDerivedRegistry()[CharacterCardStore::canonicalGlobal(name)] = formula;
    return count;
}
/// 旧格式规则与海豹模板：没有切换到它的群仍能识别它独有的名称，内置已有的不受影响。
static int registerLegacyNames(const rule_pack::Rule& rule) {
    auto& names = rule_scope::legacyNames();
    int count = 0;
    for (const auto& [name, canonical] : rule.alias) {
        if (name == toLower(canonical) || builtinAttributeName(name) || CharacterCardStore::canonicalGlobal(name) != name) continue;
        names.alias[name] = canonical; ++count;
    }
    for (const auto& [name, formula] : rule.maxima) if (!builtinAttributeName(name)) names.maxima.emplace(name, formula);
    for (const auto& [name, value] : rule.defaults) if (!builtinAttributeName(name)) names.defaults.emplace(name, value);
    for (const auto& [name, formula] : rule.derived) if (!builtinAttributeName(name)) names.derived.emplace(name, formula);
    return count;
}
static int loadJsGameSystems() {
    int n = 0;
    for (const auto& [file, text] : jsGameSystemTemplates())
        if (const auto pack = seal_rule::convert(text)) {
            const auto rule = parseRule(*pack);
            n += rule.keys.empty() ? registerRuleGlobally(rule) : registerLegacyNames(rule);
        }
    rebuildRules();
    return n;
}

/// 重新计算可切换的规则。调用者须持有 rulesLock() 写锁，或处于单线程启动期。
static void rebuildRules() {
    std::vector<RuleEntry> entries;
    const auto add = [&](const json& pack, const std::string& bundle, const std::string& plugin) {
        auto rule = std::make_shared<rule_pack::Rule>(parseRule(resolveRuleUnlocked(pack)));
        if (!rule->name.empty()) entries.push_back({std::move(rule), std::make_shared<const json>(pack), bundle, plugin});
    };
    const auto keysOf = [](const json& pack) {
        std::vector<std::string> keys;
        if (const auto set = pack.find("set"); set != pack.end() && set->is_object())
            if (const auto list = set->find("keys"); list != set->end() && list->is_array())
                for (const auto& key : *list) if (key.is_string()) keys.push_back(key.get<std::string>());
        return keys;
    };
    std::vector<std::pair<std::string, json>> templates;   // 插件文件与模板
    for (const auto& [file, text] : jsGameSystemTemplates()) if (auto pack = seal_rule::convert(text)) templates.emplace_back(file, std::move(*pack));

    for (const auto& rp : rulePacks())
        if (rp.enabled && rp.source && rp.ownerBundle.empty()) add(*rp.source, {}, {});
    for (const auto& bundle : rulePackBundles()) {
        if (!bundle.enabled) continue;
        json merged = json::object();
        bool found = false;
        for (const auto& id : bundle.pluginIds) if (id.rfind("js:", 0) == 0)
            for (const auto& [file, pack] : templates) if (file == id.substr(3)) { merged = rule_pack::merge(merged, pack); found = true; }
        const auto belongs = [&](const std::string& key) {
            return std::any_of(bundle.setKeys.begin(), bundle.setKeys.end(), [&](const std::string& own) { return toLower(own) == toLower(key); });
        };
        for (const auto& rp : rulePacks()) {
            if (!rp.enabled || !rp.source || rp.ownerBundleFolder != bundle.folder) continue;
            // 同一个包里写了其他关键字的规则文件是另一套规则，其余合并成一套。
            if (!rp.setKeys.empty() && std::none_of(rp.setKeys.begin(), rp.setKeys.end(), belongs)) { add(*rp.source, bundle.folder, {}); continue; }
            merged = rule_pack::merge(merged, *rp.source);
            found = true;
        }
        if (!found && bundle.setKeys.empty()) continue;
        auto keys = bundle.setKeys;
        for (const auto& key : keysOf(merged)) if (!belongs(key)) keys.push_back(key);
        if (merged.value("name", std::string()).empty()) merged["name"] = keys.empty() ? bundle.name : keys.front();
        if (merged.value("fullName", std::string()).empty()) merged["fullName"] = bundle.name;
        for (const auto& [field, value] : {std::pair<const char*, const std::string*>{"version", &bundle.version}, {"author", &bundle.author}, {"description", &bundle.description}})
            if (!value->empty()) merged[field] = *value;
        merged["set"]["keys"] = keys;
        add(merged, bundle.folder, {});
    }
    for (const auto& [file, pack] : templates) {
        const bool owned = std::any_of(rulePackBundles().begin(), rulePackBundles().end(), [&](const RulePackBundle& bundle) {
            return std::find(bundle.pluginIds.begin(), bundle.pluginIds.end(), "js:" + file) != bundle.pluginIds.end();
        });
        if (!owned && !keysOf(pack).empty() && pack.value("name", std::string()) != "coc7" && !dndSystem(pack.value("name", std::string())))
            add(pack, {}, file);
    }
    ruleEntries() = std::move(entries);
    ++ruleGeneration();
}

/// 加载 @p dir 下所有规则文件(rules/*.json)。返回加载的规则数。
/// 带切换关键字的规则只在切换到它的群里生效；没有的视为全局补充。
static int loadRulePacks(const std::string& dir,
                         const std::string& ownerBundle = {},
                         const std::string& ownerBundleFolder = {}, bool fallback = false,
                         const std::vector<std::string>& ownerKeys = {}) {
    int n = 0; std::error_code ec;
    const auto root = std::filesystem::path(std::u8string(dir.begin(), dir.end()));
    if (!std::filesystem::is_directory(root, ec)) return 0;
    std::vector<std::filesystem::path> files;
    for (auto& e : std::filesystem::directory_iterator(root, ec)) if (!ec && e.is_regular_file()) files.push_back(e.path());
    std::sort(files.begin(), files.end());
    for (const auto& path : files) {
        std::string fname = u8str(path.filename());
        // 接受 *.json（启用）和 *.json.disabled（停用，14 字符后缀）。
        bool enabled;
        if (fname.size() > 5 && fname.substr(fname.size() - 5) == ".json") enabled = true;
        else if (fname.size() > 14 && fname.substr(fname.size() - 14) == ".json.disabled") enabled = false;
        else continue;
        if (fallback && std::any_of(rulePacks().begin(),rulePacks().end(),[&](const RulePack& p) {
            return ruleBaseFile(p.file)==ruleBaseFile(fname);
        })) continue; // Persisted edits/disabled copies override shipped defaults.
        try {
            std::ifstream f(path, std::ios::binary);
            std::string body((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
            if (body.rfind("\xEF\xBB\xBF", 0) == 0) body.erase(0, 3);
            json j = json::parse(body);
            // 只有 entries 的是速查手册，由 .rules 读取，不进规则列表。
            if (!rule_pack::looksLikePack(j)) continue;
            if (j.value("name", std::string()).empty()) j["name"] = u8str(path.stem());
            const auto rule = parseRule(j);
            const bool scoped = !rule.keys.empty() || !ownerKeys.empty();
            const bool legacy = !j.contains("attributes") && !j.contains("extends") && !rule.check.custom();
            if (enabled && !scoped) registerRuleGlobally(rule);
            else if (enabled && legacy) registerLegacyNames(rule);
            const bool manual = j.size() <= 4 && j.contains("entries") && !j.contains("set") && !j.contains("alias") && !j.contains("attributes")
                && !j.contains("computed") && !j.contains("commands") && !j.contains("successLevels") && !j.contains("help") && !j.contains("check");
            if (manual) continue;
            RulePack p;
            p.name = rule.name;
            p.fullName = rule.fullName;
            p.version = rule.version;
            p.author = rule.author;
            p.description = rule.description;
            p.mechanics = rule.mechanics;
            p.file = fname;
            p.dir = dir;
            p.ownerBundle = ownerBundle;
            p.ownerBundleFolder = ownerBundleFolder;
            p.enabled = enabled;
            p.setKeys = rule.keys;
            p.diceSides = rule.diceSides;
            p.attributeCount = (int)rule.attributes.size();
            std::set<std::string> aliased;
            for (const auto& [alias, canonical] : rule.alias) if (alias != toLower(canonical)) aliased.insert(canonical);
            p.aliasGroups = (int)aliased.size();
            p.computedCount = (int)(rule.derived.size() + rule.maxima.size());
            p.manualCount = (int)rule.entries.size();
            p.customCheck = rule.check.custom();
            p.disableCmds = rule.disabled;
            p.cmdAlias = rule.commandAlias;
            for (const auto& [name, command] : rule.commands) p.customCmds[name] = command.script.empty() ? command.output : command.script;
            p.helpEntries = rule.help;
            p.source = std::make_shared<const json>(std::move(j));
            rulePacks().push_back(std::move(p));
            ++n;
        } catch (...) { DICE_LOG_WARN_EXCEPTION("loading rule file " + u8str(path)); }
    }
    rebuildRules();
    return n;
}
/// 重新加载规则：清空注册表 + 把同义词/算式重置为内置默认 + 重新扫描。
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
    rule_scope::legacyNames() = {};
    operation.phase("defaults_reset");
    int n = 0; for (const auto& d : dirs) n += loadRulePacks(d);
    loadRulePackBundles();   // 重新扫描 data/rulepacks/<包>/（并入各包 rules）
    if (!dirs.empty()) n += loadRulePacks("i18n/rules", {}, {}, true);
    operation.phase("rule_files_loaded");
    loadModelTemplates();    // 规则 mod 的 model/*.xml 属性别名（alias 已被 resetAliases 清空，须重注册）
    operation.detail("packs=" + std::to_string(rulePacks().size()));
    return n;
}
/// 各启用规则包的 lua/ 与 js/ 子目录（UTF-8 路径串），供 luaMod/jsMod.setExtraDirs 附加加载。
static void packPluginDirs(std::vector<std::string>& luaDirs, std::vector<std::string>& jsDirs) {
    luaDirs = bundleDirs("lua");
    jsDirs = bundleDirs("js");
}
/// 各启用规则包里存在的 @p sub 子目录（UTF-8）。
static std::vector<std::string> bundleDirs(const std::string& sub) {
    namespace fs = std::filesystem; std::error_code ec;
    std::vector<std::string> out;
    std::shared_lock<std::shared_mutex> lk(rulesLock());
    for (const auto& b : rulePackBundles()) {
        const std::string dir = b.dir + "/" + sub;
        if (b.enabled && fs::is_directory(fs::path(std::u8string(dir.begin(), dir.end())), ec)) out.push_back(dir);
    }
    return out;
}

/// 抽牌使用的目录：随包、规则包、用户目录，后面的覆盖前面的同名牌堆。
static std::vector<std::string> deckDirectories() {
    auto dirs = bundleDirs("decks");
    dirs.insert(dirs.begin(), "decks");
    dirs.push_back("data/decks");
    return dirs;
}

/// 加载 data/rulepacks/*/：建 bundle 注册表 + 把各启用包的 rules/ 并入 rulePacks()。
/// helpdoc/ 由 loadHelpDocs() 另扫；lua/js 由各自管理器另扫（main 注入 packOwns）。返回包数。
/// ⚠️ 修改 rulePacks()，须在无服务期或 rulesLock 写锁下调用。
static int loadRulePackBundles() {
    namespace fs = std::filesystem; std::error_code ec;
    rulePackBundles().clear();
    if (!fs::is_directory("data/rulepacks", ec)) { rebuildRules(); return 0; }
    // Windows 上 path::string() 对非 ASCII 会产出系统码页（非 UTF-8）→ JSON 出代理字符、
    // 前端拿回的 folder 对不上真实目录。统一用 u8string 取 UTF-8。
    int n = 0;
    for (auto& e : fs::directory_iterator("data/rulepacks", ec)) {
        if (ec || !e.is_directory()) continue;
        std::string folder = u8str(e.path().filename());
        if (folder.rfind("_imp_", 0) == 0 || folder.rfind("_install_", 0) == 0) continue;  // 忽略异常中断留下的事务目录。
        RulePackBundle b;
        const std::string base = ruleBaseFile(folder);
        b.name = base; b.folder = folder; b.dir = u8str(e.path()); b.enabled = base == folder;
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
        if (b.enabled) {   // rules/ 并入全局 rulePacks()
            size_t before = rulePacks().size();
            b.ruleFiles = loadRulePacks(u8str(e.path() / "rules"), b.name, b.folder, false, b.setKeys);
            for (size_t i = before; i < rulePacks().size(); ++i) {
                b.cmdCount += (int)rulePacks()[i].customCmds.size() + (int)rulePacks()[i].cmdAlias.size();
                b.ruleNames.push_back(rulePacks()[i].file);
                if (b.setKeys.empty()) for (auto& k : rulePacks()[i].setKeys) b.setKeys.push_back(k);
            }
        } else {
            for (auto& r : fs::directory_iterator(e.path() / "rules", fe)) if (r.path().extension() == ".json") { ++b.ruleFiles; b.ruleNames.push_back(u8str(r.path().filename())); }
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
        for (const auto& [sub, names] : {std::pair<const char*, std::vector<std::string>*>{"decks", &b.deckFiles}, {"card-templates", &b.cardFiles}})
            if (fs::is_directory(e.path() / sub, fe))
                for (auto& item : fs::directory_iterator(e.path() / sub, fe)) if (item.is_regular_file()) names->push_back(u8str(item.path().filename()));
        std::error_code de;
        // pluginIds 用于 gating 比对，须与「实际加载的 mod 名/文件名」同编码。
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
    rebuildRules();
    return n;
}
