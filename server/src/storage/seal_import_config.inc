// Included by seal_import.h: serve.yaml → DiceNext 配置。

struct ConfigCounts { int masters = 0, notices = 0, settings = 0, defaultCocRule = 0; bool repliesEnabled = true; };

inline std::string scalar(const YAML::Node& root, const char* key) {
    return root[key] && root[key].IsScalar() ? root[key].Scalar() : std::string();
}
inline std::vector<std::string> strings(const YAML::Node& root, const char* key) {
    std::vector<std::string> out;
    if (root[key] && root[key].IsSequence()) for (const auto& item : root[key]) if (item.IsScalar()) out.push_back(item.Scalar());
    return out;
}
/// Go 的时长写法（720h0m0s）→ 整天数，不足一天的部分进一。
inline int durationDays(const std::string& text) {
    double seconds = 0;
    for (size_t i = 0; i < text.size();) {
        size_t used = 0;
        double value = 0;
        try { value = std::stod(text.substr(i), &used); } catch (...) { return 0; }
        i += used;
        const char unit = i < text.size() ? text[i++] : 'n';
        seconds += value * (unit == 'h' ? 3600 : unit == 'm' ? 60 : unit == 's' ? 1 : 1e-9);
    }
    return seconds > 0 && seconds < 86400.0 * 36500 ? static_cast<int>(std::ceil(seconds / 86400)) : 0;
}

inline ConfigCounts importConfig(Context& ctx, const fs::path& dice, ImportResult& result) {
    ConfigCounts counts;
    const auto file = dice / "serve.yaml";
    if (!fs::exists(file)) return counts;
    if (!res::safePath(dice, file)) throw std::runtime_error("serve.yaml 是链接或超出所选目录");
    const auto root = YAML::Load(readFile(file));
    if (!root.IsMap()) throw std::runtime_error("serve.yaml 的内容不是键值对");
    Notes notes;
    auto& cfg = ctx.cfg;
    const ConfigManager defaults(cfg.configPath());   // 仍是默认值的设置视为未设置过
    const auto set = [&](const char* path, const json& value, const char* label) {
        const auto current = cfg.get<json>(path, json());
        if (current == value) return;
        if (!ctx.opts.overwriteData && !current.is_null() && current != defaults.get<json>(path, json())) { notes.add("保留现有设置；未授权覆盖数据", label, "skipped"); return; }
        cfg.set<json>(path, value); ++counts.settings;
    };
    const auto on = [&](const char* key) { return scalar(root, key) == "true"; };

    auto masters = cfg.get<json>("dice/masters", json::array());
    if (!masters.is_array()) masters = json::array();
    auto notice = cfg.get<json>("dice/notice", json::object());
    if (!notice.is_object()) notice = json::object();
    if (!notice.contains("windows") || !notice["windows"].is_array()) notice["windows"] = json::array();
    const auto accountFor = [&](const Address& id) { return id.platform == ctx.opts.targetPlatform ? ctx.opts.targetAdapterId : std::string(); };
    for (const auto& unified : strings(root, "diceMasters")) {
        const auto id = address(unified, ctx.opts);
        if (!id || id.group) { if (!interfaceTest(unified)) notes.add("来自 DiceNext 不支持的平台，未导入", "骰主 " + unified); continue; }
        const json item{{"platform", id.platform}, {"adapter_id", accountFor(id)}, {"id", id.id}};
        if (std::find(masters.begin(), masters.end(), item) != masters.end()) continue;
        masters.push_back(item); ++counts.masters;
    }
    for (const auto& unified : strings(root, "noticeIds")) {
        const auto id = address(unified, ctx.opts);
        if (!id) { if (!interfaceTest(unified)) notes.add("来自 DiceNext 不支持的平台，未导入", "通知窗口 " + unified); continue; }
        const bool known = std::any_of(notice["windows"].begin(), notice["windows"].end(), [&](const json& window) {
            return window.is_object() && window.value("platform", std::string()) == id.platform && window.value("chat_id", std::string()) == id.id
                && window.value("adapter_id", std::string()) == accountFor(id) && window.value("is_group", true) == id.group;
        });
        if (known) continue;
        notice["windows"].push_back({{"platform", id.platform}, {"adapter_id", accountFor(id)}, {"chat_id", id.id},
            {"is_group", id.group}, {"level_mask", 15}, {"events", json::array()}});
        ++counts.notices;
    }
    if (counts.masters) cfg.set<json>("dice/masters", masters);
    if (counts.notices) cfg.set<json>("dice/notice", notice);

    if (const auto prefixes = strings(root, "commandPrefix"); !prefixes.empty()) {
        json list = json::array();
        for (const auto& prefix : prefixes) if (!prefix.empty()) list.push_back(prefix);
        // 与两边默认值相同时不写，免得把默认配置固定下来。
        const std::set<std::string> chosen(prefixes.begin(), prefixes.end()), usual{".", "。", "!", "！", "/"};
        if (!list.empty() && !std::includes(usual.begin(), usual.end(), chosen.begin(), chosen.end())) set("dice/command_prefixes", list, "指令前缀");
    }
    try { counts.defaultCocRule = std::stoi(scalar(root, "defaultCocRuleIndex")); } catch (...) {}
    if (counts.defaultCocRule >= 1 && counts.defaultCocRule <= 5) set("dice/default_coc_rule", counts.defaultCocRule, "默认 COC 房规");
    else if (counts.defaultCocRule) notes.add("DiceNext 没有这种 COC 房规，未导入", "默认房规" + std::to_string(counts.defaultCocRule));
    if (const auto comment = scalar(root, "friendAddComment"); !comment.empty()) {
        set("events/friend_policy", "keyword", "加好友处理方式");
        set("events/friend_keyword", comment, "加好友验证信息");
    }
    if (on("refuseGroupInvite")) set("events/group_invite_policy", "reject", "入群邀请处理方式");
    if (on("trustOnlyMode")) {
        if (!on("refuseGroupInvite")) set("events/group_invite_policy", "whitelist", "入群邀请处理方式");
        set("dice/whitelist_only", true, "仅白名单可用");
    }
    if (scalar(root, "QQEnablePoke") == "false") set("events/poke_enabled", false, "戳一戳");
    if (scalar(root, "playerNameWrapEnable") == "false") {
        set("dice/nick_prefix", "", "玩家名称外框");
        set("dice/nick_suffix", "", "玩家名称外框");
    }
    if (const auto days = durationDays(scalar(root, "quitInactiveThreshold")); days > 0) set("dice/group_clean_days", days, "不活跃群自动退出");
    counts.repliesEnabled = scalar(root, "customReplyConfigEnable") != "false";

    const auto unsupported = [&](bool used, const char* label) { if (used) notes.add("DiceNext 没有对应的设置，未导入", label); };
    unsupported(on("aliveNoticeEnable"), "定时存活通知");
    unsupported(on("rateLimitEnabled"), "刷屏限制");
    unsupported(on("mailEnable"), "邮件通知");
    unsupported(on("publicDiceEnable"), "公骰登记");
    if (const auto bans = root["banList"]; bans && bans.IsMap()) {
        if (scalar(bans, "banBehaviorQuitPlaceImmediately") == "true" || scalar(bans, "banBehaviorQuitIfAdmin") == "true")
            notes.add("请在 DiceNext 的黑名单设置中选择退群方式，未自动更改", "黑名单用户所在群的退群方式");
    }
    if ((counts.masters || counts.notices || counts.settings) && !cfg.save()) throw std::runtime_error("无法保存迁入的设置");
    notes.flush(result);
    return counts;
}
