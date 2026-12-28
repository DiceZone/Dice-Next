// 规则的运行部分：当前规则的选择、属性取值、脚本、检定与规则指令。由 command_router.h 在类内引用。

// ─── 当前规则 ────────────────────────────────────────────────

/// 规则设置：群聊按群保存，私聊按玩家保存。
std::string ruleSetting(const Message& msg, const std::string& key) const {
    return msg.type == MessageType::kPrivate ? getUserSettingOf(msg.senderId, "", key) : getGroupSetting(msg, key);
}
void setRuleSetting(const Message& msg, const std::string& key, const std::string& value) {
    if (msg.type == MessageType::kPrivate) setUserSetting(msg, key, value);
    else setGroupSetting(msg, key, value);
}
static std::string ruleScopeKey(const Message& msg) {
    std::string card;
    if (msg.extra.is_object()) if (const auto it = msg.extra.find("__card"); it != msg.extra.end() && it->is_string()) card = it->get<std::string>();
    return msg.platform + "\n" + msg.adapterId + "\n" + (msg.type == MessageType::kPrivate ? std::string() : msg.targetId)
        + "\n" + msg.senderId + "\n" + card;
}
/// 切换到的规则名；没有切换时看人物卡的类型，再没有则为空。
std::string selectedRule(const Message& msg) const {
    std::string name = ruleSetting(msg, "ruleSystem");
    if (name.empty())
        if (const auto type = cards_.getValueByName(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)), "__Type"); type && type->is_string())
            name = type->get<std::string>();
    return name;
}
std::string defaultRule() const { return cfg_.get<std::string>("dice/default_rule", std::string()); }
/// 群里用 .setrule 写的修改；没有时为空对象。
json ruleOverlay(const Message& msg) const {
    const auto text = ruleSetting(msg, "ruleOverlay");
    auto overlay = text.empty() ? json::object() : json::parse(text, nullptr, false);
    return overlay.is_object() ? overlay : json::object();
}
std::shared_ptr<const rule_pack::Rule> loadRule(const Message& msg) const {
    std::string name = selectedRule(msg);
    if (name.empty()) name = defaultRule();
    if (name.empty()) name = "coc7";
    const auto overlayText = ruleSetting(msg, "ruleOverlay");
    std::shared_lock<std::shared_mutex> lock(rulesLock());
    const auto* entry = findRuleUnlocked(name);
    if (overlayText.empty()) return entry ? entry->rule : nullptr;

    // 解析一次后留用；规则重新加载或内容修改后，键会不同。
    static std::mutex cacheMutex;
    static std::unordered_map<std::string, std::shared_ptr<const rule_pack::Rule>> cache;
    const auto key = std::to_string(ruleGeneration()) + "\n" + name + "\n" + overlayText;
    std::lock_guard<std::mutex> cacheLock(cacheMutex);
    if (const auto it = cache.find(key); it != cache.end()) return it->second;
    auto overlay = json::parse(overlayText, nullptr, false);
    if (!overlay.is_object()) return entry ? entry->rule : nullptr;
    json base = entry ? entry->rule->source : json{{"name", name}, {"__coc", true}};
    if (const auto pack = overlay.find("__pack"); pack != overlay.end() && pack->is_object()) base = resolveRuleUnlocked(*pack);
    overlay.erase("__pack");
    auto rule = std::make_shared<const rule_pack::Rule>(parseRule(rule_pack::merge(std::move(base), overlay)));
    if (cache.size() >= 256) cache.clear();
    cache.emplace(key, rule);
    return rule;
}
std::shared_ptr<const rule_pack::Rule> activeRule(const Message& msg) const {
    if (const auto* frame = rule_scope::current(); frame && (frame->sample || frame->key == ruleScopeKey(msg))) return frame->rule;
    return loadRule(msg);
}
/// 处理 @p msg 期间，名称与算式按它的规则解析。不得在持有 rulesLock() 时建立。
class RuleScope {
public:
    RuleScope(const CommandRouter& router, const Message& msg) {
        const auto* frame = rule_scope::current();
        auto key = ruleScopeKey(msg);
        if (frame && (frame->sample || frame->key == key)) return;
        auto rule = router.loadRule(msg);
        if (rule && !rule->texts.empty()) texts_.emplace(rule->texts);
        guard_.emplace(rule_scope::Frame{std::move(key), std::move(rule)});
    }
private:
    std::optional<rule_scope::Guard> guard_;
    std::optional<I18n::TextScope> texts_;
};

/// 没有个人默认骰时的面数：本群设置，其次是私聊或后台默认规则的设置。
std::string windowDefaultDice(const Message& msg) const {
    if (auto faces = getGroupSetting(msg, "groupDefaultDice"); !faces.empty()) return faces;
    if (defaultRule().empty() && ruleSetting(msg, "ruleSystem").empty()) return {};
    const auto rule = activeRule(msg);
    return rule && rule->diceSides > 0 ? std::to_string(rule->diceSides) : std::string();
}

// ─── 属性取值 ────────────────────────────────────────────────

/// 人物卡上录入的数值；试运行时取编辑器里填写的数值。
std::optional<int> cardValue(const Message& msg, const std::string& name) const {
    if (const auto* sample = rule_scope::sample()) {
        const auto it = sample->find(CharacterCardStore::canonical(name));
        return it == sample->end() ? std::nullopt : std::optional<int>(it->second);
    }
    return cards_.getAttr(msg.senderId, cardScope(msg), name);
}
/// 没有录入时的算式。调用者须持有 rulesLock()。
static std::string ruleFormulaUnlocked(const std::string& canonical) {
    const auto* rule = rule_scope::rule();
    if (rule) {
        if (const auto it = rule->derived.find(canonical); it != rule->derived.end()) return it->second;
        if (!rule->coc || rule->defaults.count(canonical)) return {};
    }
    for (const auto* table : {&rulePackDerivedRegistry(), &derivedRegistry()})
        if (const auto it = table->find(canonical); it != table->end()) return it->second;
    const auto& names = rule_scope::legacyNames().derived;
    const auto it = names.find(canonical);
    return it == names.end() ? std::string() : it->second;
}
/// 上限的算式。调用者须持有 rulesLock()。
static std::string ruleMaximumUnlocked(const std::string& canonical) {
    const auto* rule = rule_scope::rule();
    if (rule) {
        if (const auto it = rule->maxima.find(canonical); it != rule->maxima.end()) return it->second;
        if (!rule->coc) return {};
    }
    for (const auto* table : {&computedRegistry(), &rule_scope::legacyNames().maxima})
        if (const auto it = table->find(canonical); it != table->end()) return it->second;
    return {};
}
/// 内置算式写法认不出时按 DiceScript 计算，可以使用规则里定义的函数。
std::optional<int> scriptFormula(const Message& msg, const std::string& formula) const {
    thread_local int depth = 0;
    if (depth >= 8) return std::nullopt;   // 互相引用
    ++depth;
    auto* router = const_cast<CommandRouter*>(this);   // 只取值，不写人物卡
    ScriptBindings bindings;
    const auto run = router->runDiceScript(msg, formula, rollOptions(msg).defaultFaces, ScriptRun::kExpression, &bindings);
    --depth;
    if (!run.ok || run.value < (std::numeric_limits<int>::min)() || run.value > (std::numeric_limits<int>::max)()) return std::nullopt;
    return static_cast<int>(run.value);
}

// ─── 规则脚本 ────────────────────────────────────────────────

static json scriptNumber(long long value) { return {{"t", 0}, {"v", value}}; }
static json scriptText(const std::string& value) { return {{"t", 2}, {"v", value}}; }
static json scriptArgument(const std::string& value) {
    const size_t sign = !value.empty() && (value[0] == '-' || value[0] == '+') ? 1 : 0;
    return value.size() > sign && value.size() < 10 && isAllDigits(value.substr(sign)) ? scriptNumber(std::stol(value)) : scriptText(value);
}
/// 登记脚本变量的各种写法。规则自己有同名属性时以属性为准。
static void bindScript(ScriptBindings& bindings, std::initializer_list<const char*> names, const json& value) {
    const auto* rule = rule_scope::rule();
    for (const char* name : names) if (!rule || !rule->canonical(name)) bindings.values[name] = value;
}
ScriptBindings scriptBindings(const Message& msg, const std::string& arg) const {
    ScriptBindings out;
    const auto nick = displayNameRaw(msg);
    bindScript(out, {"nick", "昵称", "暱稱", "名字", "$t玩家", "$t玩家_RAW"}, scriptText(nick));
    bindScript(out, {"user", "qq"}, scriptText(msg.senderId));
    bindScript(out, {"group", "群号", "群號"}, scriptText(msg.targetId));
    bindScript(out, {"self", "骰娘"}, scriptText(resolveSelfCall(msg)));
    const auto now = std::time(nullptr);
    bindScript(out, {"date", "日期"}, scriptText(utils::formatTimeInTimezone(now, "%Y-%m-%d")));
    bindScript(out, {"time", "时间", "時間"}, scriptText(utils::formatTimeInTimezone(now, "%H:%M:%S")));
    bindScript(out, {"arg", "参数", "參數"}, scriptArgument(arg));
    std::istringstream words(arg);
    for (int i = 1; i <= 9; ++i) {
        std::string word;
        words >> word;
        const auto index = std::to_string(i);
        const auto value = scriptArgument(word);
        for (const char* name : {"arg", "参数", "參數"}) bindScript(out, {(name + index).c_str()}, value);
    }
    const auto target = atTarget(msg);
    bindScript(out, {"target", "目标", "目標"}, scriptText(target.empty() ? "" : displayNameRaw(playerView(msg, target))));
    return out;
}
/// 模板：{算式} 输出结果，{% 语句 %} 只执行。
RoutedExpressionResult runTemplate(const Message& msg, std::string text, ScriptBindings& bindings) {
    std::erase(text, '\x1e');
    for (size_t at = 0; (at = text.find("\\n", at)) != std::string::npos; ++at) text.replace(at, 2, "\n");
    for (size_t at = 0; (at = text.find("%}", at)) != std::string::npos; at += 7) text.insert(at, "; '' ");
    return runDiceScript(msg, "\x1e" + text + "\x1e", rollOptions(msg).defaultFaces, ScriptRun::kText, &bindings);
}
/// 脚本给有上限的属性赋值时，超出上限则返回上限。
std::optional<int> cappedScriptValue(const Message& msg, const std::string& name, const json& value, const std::map<std::string, json>& written) const {
    const auto* rule = rule_scope::rule();
    if (!rule || !rule->maxima.count(name) || !value.is_object() || !value.contains("v") || !value["v"].is_number()) return std::nullopt;
    const auto maximum = sheetCap(name, msg, [&](const std::string& other) -> std::optional<int> {
        const auto it = written.find(other);
        if (it == written.end() || !it->second.is_object() || !it->second.contains("v") || !it->second["v"].is_number()) return std::nullopt;
        return static_cast<int>((std::clamp)(it->second["v"].get<double>(), -1e9, 1e9));
    });
    return maximum && value["v"].get<double>() > *maximum ? maximum : std::nullopt;
}
/// 脚本里赋值过的属性写回人物卡。
bool applyScriptWrites(const Message& msg, const ScriptBindings& bindings) {
    std::map<std::string, int> changes;
    for (const auto& [name, value] : bindings.written) {
        if (name.starts_with("$") || bindings.values.count(name) || !value.is_object() || !value.contains("v") || !value["v"].is_number()
            || (value.value("t", -1) != 0 && value.value("t", -1) != 1)) continue;
        changes[CharacterCardStore::canonical(name)] = static_cast<int>((std::clamp)(value["v"].get<double>(), -1e9, 1e9));
    }
    if (changes.empty()) return true;
    if (auto* sample = rule_scope::sample()) { for (const auto& [name, value] : changes) (*sample)[name] = value; return true; }
    if (cards_.cardLocked(msg.senderId, cardScope(msg), "w")) return false;
    for (const auto& [name, value] : changes) cards_.setAttr(msg.senderId, cardScope(msg), name, value);
    maybeAutoSn(msg);
    return true;
}

// ─── 自定义检定 ──────────────────────────────────────────────

inline static thread_local std::string s_ruleError;   // 最近一次规则脚本的错误，供编辑器显示

std::string ruleScriptError(Locale loc, const std::string& where, const std::string& error) const {
    s_ruleError = error;
    if (!rule_scope::sample()) DICE_LOG_WARN("规则的「{}」执行失败：{}", where, error);
    return i18n_.tr(loc, "fun.rulecmd.fail", {{"cmd", where}});
}
/// `15`、`dc15`、`难度15`：@p marked 时必须写出前缀。
static std::optional<int> takeDifficultyClass(const std::string& token, bool marked) {
    std::string digits = toLower(token);
    bool prefixed = false;
    for (const std::string prefix : {"dc", "难度", "難度", "/"})
        if (digits.starts_with(prefix)) { digits.erase(0, prefix.size()); prefixed = true; break; }
    if (digits.empty() || digits.size() > 7 || !isAllDigits(digits) || (marked && !prefixed)) return std::nullopt;
    return parseIntOr(digits, 0);
}
static SuccessLevel ruleGrade(const std::string& grade) {
    return grade == "critical" ? SuccessLevel::kCritical : grade == "extreme" ? SuccessLevel::kExtreme : grade == "hard" ? SuccessLevel::kHard
        : grade == "success" || grade == "regular" ? SuccessLevel::kRegular : grade == "fumble" ? SuccessLevel::kFumble : SuccessLevel::kFailure;
}
/// 去掉检定参数开头的奖励、惩罚标记：b、p2、优势、劣势。
static void takeEdge(std::string& s, bool glued, char& edge, int& count) {
    for (const auto& [word, kind] : {std::pair<const char*, char>{"优势", 'b'}, {"優勢", 'b'}, {"劣势", 'p'}, {"劣勢", 'p'}})
        if (s.starts_with(word)) { edge = kind; s = trim(s.substr(std::strlen(word))); return; }
    const auto [token, after] = splitCommand(s);
    const auto lower = toLower(token);
    if (lower == "adv" || lower == "dis") { edge = lower == "adv" ? 'b' : 'p'; s = trim(after); return; }
    if (lower.empty() || (lower[0] != 'b' && lower[0] != 'p')) return;
    size_t end = 1;
    while (end < lower.size() && std::isdigit(static_cast<unsigned char>(lower[end]))) ++end;
    const auto next = end < lower.size() ? static_cast<unsigned char>(lower[end]) : 0;
    if (next && next < 0x80 && next != '(' && !(glued && std::isalpha(next))) return;
    edge = lower[0];
    count = (std::clamp)(end > 1 ? parseIntOr(lower.substr(1, end - 1), 1) : 1, 1, 9);
    s = trim(s.substr(end));
}
/// 引擎的过程文字形如「2d20kh1=15[2d20kh1={15 3}]=15」，取出中间的点数部分；「b=11[D100=11,奖励9]=11」取出方括号。
static std::string diceProcess(const std::string& expression, long long value, const std::string& detail) {
    const auto number = std::to_string(value);
    const auto lead = expression + "=" + number + "[" + expression + "=", tail = "]=" + number;
    static const std::regex bonus("^[bBpP]\\d*$");
    if (std::regex_match(expression, bonus)) {
        const auto open = detail.find('['), close = detail.rfind(']');
        return open != std::string::npos && close != std::string::npos && close > open ? detail.substr(open, close - open + 1) : std::string();
    }
    if (detail.size() <= lead.size() + tail.size() || !detail.starts_with(lead) || !detail.ends_with(tail)) {
        const auto plain = expression + "=";
        const auto end = "=" + number;
        return detail.size() > plain.size() + end.size() && detail.starts_with(plain) && detail.ends_with(end)
            ? detail.substr(plain.size(), detail.size() - plain.size() - end.size()) : std::string();
    }
    return detail.substr(lead.size(), detail.size() - lead.size() - tail.size());
}

std::string handleRuleCheck(Locale loc, const Message& message, const std::string& rest, const Message& origin,
                            bool hidden, bool glued, char edge = 0, int edgeCount = 1) {
    Message msg = message;
    const auto rule = activeRule(msg);
    const auto& check = rule->check;
    std::string s = trim(rest);
    int times = 1;
    if (const auto mark = s.find('#'); mark != std::string::npos && isAllDigits(s.substr(0, mark))) {
        times = (std::clamp)(parseIntOr(s.substr(0, mark), 1), 1, 10);
        s = trim(s.substr(mark + 1));
    }
    if (!edge) takeEdge(s, glued, edge, edgeCount);
    if ((edge == 'b' && check.bonus.empty()) || (edge == 'p' && check.penalty.empty())) return i18n_.tr(loc, "rule.check.no_edge");
    std::optional<int> fixed;
    if (const auto parsed = parseCheckRollOverride(s); parsed.present && isFixedRollPreview(parsed)) {
        const auto result = parsed.valid ? engine_.roll(parsed.expression) : DiceResult{};
        if (!parsed.valid || !result.ok()) return i18n_.tr(loc, "dice.check.preview_invalid");
        fixed = result.modifiedTotal;
        s = trim(parsed.rest);
    }
    if (atTarget(msg).empty()) selectNamedCard(msg, s);

    // ── 技能、加值、难度、原因 ──
    const bool usesTarget = check.usesTarget(), usesModifier = check.usesModifier();
    const bool usesSkill = usesModifier || check.mentions({"技能", "技能名", "skill", "skillName"});
    std::string label, name;
    long long skill = 0, modifier = 0;
    std::optional<int> difficulty;
    auto [first, after] = splitCommand(s);
    after = trim(after);
    if (first.empty() && usesSkill) return i18n_.tr(loc, "dice.check.need_value");
    if (const auto stated = usesTarget ? takeDifficultyClass(first, true) : std::nullopt) difficulty = stated;
    else if (!first.empty()) {
        std::string spec = first, remaining = after;
        while (!remaining.empty()) {   // 力量 +2
            const auto [token, more] = splitCommand(remaining);
            if (!arith::isModifierTail(token)) break;
            spec += token;
            remaining = trim(more);
        }
        std::optional<long long> value;
        name = label = first;
        const size_t digits = first.find_first_of("0123456789");
        if (const auto stored = checkAttribute(msg, first)) value = *stored;
        else if (isAllDigits(first)) value = parseIntOr(first, 0);
        else if (digits != std::string::npos && digits > 0 && isAllDigits(first.substr(digits))
                 && !arith::hasArithmetic(first)) {   // 力量60
            name = label = trim(first.substr(0, digits));
            value = parseIntOr(first.substr(digits), 0);
        }
        if (value) skill = *value;
        if (!value || spec != first) {
            // 规则用到加值时，把第一个加减号之后的部分单独算出来。
            const size_t split = spec.find_first_of("+-", 1);
            const bool apart = usesModifier && split != std::string::npos && spec.find_first_of("(*") == std::string::npos;
            const auto base = apart ? spec.substr(0, split) : spec;
            const auto outcome = evaluateCheckExpression(msg, base);
            const auto direct = outcome && outcome->value ? std::optional<long long>(*outcome->value) : apart && value ? value : std::nullopt;
            if (direct) {
                skill = *direct;
                label = spec + (outcome ? checkDiceNote(*outcome) : std::string());
                name = spec.substr(0, spec.find_first_of("+-*/%^("));
                if (apart) {
                    const auto extra = evaluateCheckExpression(msg, "0" + spec.substr(split));
                    if (!extra || !extra->value) return i18n_.tr(loc, "dice.check.bad_expression", {{"expr", spec}});
                    modifier = *extra->value;
                }
                after = remaining;
                value = direct;
            } else if (value) value.reset();
        }
        if (!value) {
            if (usesSkill) return i18n_.tr(loc, "dice.check.no_card", {{"attr", first}});
            after = s;   // 检定不看技能时整段是原因
            name.clear(); label.clear();
        } else {
            const auto [token, more] = splitCommand(after);
            if (usesTarget) {
                if (const auto stated = takeDifficultyClass(token, false)) { difficulty = stated; after = trim(more); }
            } else if (isAllDigits(token) && !token.empty() && usesSkill) { skill = parseIntOr(token, 0); after = trim(more); }
        }
    }
    const std::string reason = after;

    // ── 掷骰与判定 ──
    ScriptBindings bindings = scriptBindings(msg, reason);
    bindScript(bindings, {"原因", "reason"}, scriptText(reason));
    bindScript(bindings, {"技能名", "skillName"}, scriptText(label));
    const int faces = rule->diceSides > 0 ? rule->diceSides : rollOptions(msg).defaultFaces;
    // 检定变量不能被人物卡上的同名项目替换。
    const auto bind = [&](std::initializer_list<const char*> names, const json& value) { for (const char* each : names) bindings.values[each] = value; };
    bind({"技能", "skill"}, scriptNumber(skill));
    bind({"加值", "mod"}, scriptNumber(modifier));
    bind({"数量", "數量", "count"}, scriptNumber(edgeCount));
    const auto compute = [&](const std::string& expression) { return runDiceScript(msg, expression, faces, ScriptRun::kExpression, &bindings); };
    if (usesTarget && !difficulty && !check.target.empty()) {
        const auto run = compute(check.target);
        if (!run.ok) return ruleScriptError(loc, "dc", run.error);
        difficulty = static_cast<int>(run.value);
    }
    bind({"难度", "難度", "dc"}, scriptNumber(difficulty.value_or(0)));
    const auto written = [](long long value) { return value < 0 ? "(" + std::to_string(value) + ")" : std::to_string(value); };
    // 显示和掷骰时把变量换成数值，5a11 这类写法也要求是数字。
    const auto substitute = [&](std::string expression) {
        for (const auto& [names, value] : {std::pair<std::vector<std::string>, long long>{{"(技能)", "技能", "skill"}, skill},
                {{"加值", "mod"}, modifier}, {{"难度", "難度", "dc"}, difficulty.value_or(0)}, {{"(数量)", "(數量)", "数量", "數量", "count"}, edgeCount}})
            for (const auto& each : names) expression = rule_pack::replaceName(expression, each, written(value));
        return expression;
    };
    std::string expression = edge == 'b' ? check.bonus : edge == 'p' ? check.penalty : check.dice;
    if (edgeCount > 1 && (expression == "b" || expression == "p")) expression += std::to_string(edgeCount);
    expression = substitute(expression);

    // 与技能比大小的规则在过程里带上技能值：1d100=18/50。
    const bool underSkill = !rule_pack::mentionsAny(check.dice, {"技能", "skill"}) && std::any_of(check.levels.begin(), check.levels.end(),
        [](const rule_pack::Level& level) { return rule_pack::mentionsAny(level.when, {"技能", "skill"}); });
    std::string out;
    for (int round = 0; round < times; ++round) {
        RoutedExpressionResult roll;
        if (fixed) { roll.ok = true; roll.value = *fixed; roll.detail = std::to_string(*fixed); roll.individualResults = {*fixed}; }
        else roll = compute(expression);
        if (!roll.ok) return ruleScriptError(loc, expression, roll.error);
        json list = json::array();
        for (const int face : roll.individualResults) list.push_back(scriptNumber(face));
        bind({"出目", "roll"}, scriptNumber(roll.value));
        bind({"骰点", "骰點", "rolls"}, {{"t", 6}, {"v", {{"list", list}}}});
        long long total = roll.value;
        const auto dice = diceProcess(expression, roll.value, roll.detail);   // 各颗骰子的点数，只有一颗时为空
        std::string process = fixed ? roll.detail : dice.empty() ? expression + "=" + std::to_string(roll.value)
            : dice.starts_with("[") ? std::to_string(roll.value) + dice
            : expression + "=" + dice + (dice.starts_with("成功") ? "" : "=" + std::to_string(roll.value));
        if (check.total.empty() && underSkill) process += "/" + std::to_string(skill);
        if (!check.total.empty()) {
            const auto run = compute(check.total);
            if (!run.ok) return ruleScriptError(loc, "total", run.error);
            total = run.value;
            auto shown = substitute(check.total);
            const bool readable = shown.size() < 120 && shown.find_first_of("?{;") == std::string::npos;
            for (const char* each : {"出目", "roll"}) shown = rule_pack::replaceName(shown, each, std::to_string(roll.value) + (dice.starts_with("[") ? dice : "[" + expression + (dice.empty() ? "" : "=" + dice) + "]"));
            process = readable ? shown + "=" + std::to_string(total)
                                                                                              : roll.detail + " → " + std::to_string(total);
        }
        bind({"结果", "結果", "total"}, scriptNumber(total));

        const rule_pack::Level* reached = nullptr;
        bool unknown = false;   // 没有给出难度时，成败未定
        for (const auto& level : check.levels) {
            if (usesTarget && !difficulty && rule_pack::mentionsAny(level.when, {"难度", "難度", "dc"})) { unknown = true; continue; }
            if (level.when.empty()) { if (!unknown) reached = &level; break; }
            const auto run = compute(level.when);
            if (!run.ok) return ruleScriptError(loc, level.name, run.error);
            if (run.value != 0) { reached = &level; break; }
        }
        const std::string levelName = reached ? reached->name : std::string();
        bind({"判定", "result"}, scriptText(levelName));
        bind({"过程", "過程", "detail"}, scriptText(process));
        if (round) out += "\n";
        if (!check.reply.empty()) {
            const auto run = runTemplate(msg, check.reply, bindings);
            if (!run.ok) return ruleScriptError(loc, "reply", run.error);
            out += run.detail;
        } else {
            auto args = outcomeArgs(displayName(msg), label, reason, process, static_cast<int>(total), static_cast<int>(skill), {levelName, ContentFormat::kPlainText});
            args["dc"] = difficulty ? i18n_.tr(loc, "rule.check.dc", {{"dc", std::to_string(*difficulty)}}) : std::string();
            I18n::putFragment(args, "verdict", levelName.empty() ? ReplyContent{} : i18n_.trFragment(loc, "rule.check.verdict", {{"level", levelName}}));
            out += i18n_.tr(loc, std::string(label.empty() ? "rule.check.plain" : "rule.check.result") + (reason.empty() ? "" : "_reason"), args);
        }
        if (reached && !reached->text.empty()) {
            const auto run = runTemplate(msg, reached->text, bindings);
            if (!run.ok) return ruleScriptError(loc, reached->name, run.error);
            if (!run.detail.empty()) out += "\n" + run.detail;
        }
        if (!fixed && !rule_scope::sample()) {
            if (reached && !name.empty() && !isAllDigits(name)) {
                const auto grade = ruleGrade(reached->grade);
                recordRollStat(msg, name, grade);
                if (rule->coc && !edge && levelRank(grade) >= 2) markGrowth(msg, name);
            }
            static const std::regex plain("^\\d*[dD](\\d+)$");
            if (std::smatch match; std::regex_match(expression, match, plain) && match[1].length() < 6)
                recordDiceSamples(msg, std::stoi(match[1]), roll.individualResults);
        }
    }
    s_replyCat = "roll";
    if (!applyScriptWrites(msg, bindings)) return i18n_.tr(loc, "card.locked_w");
    if (hidden) {
        sendPrivate(origin, out, msg);
        return i18n_.tr(loc, "dice.check.hidden", {{"nick", displayName(msg)}, {"attr", label}});
    }
    return out;
}

// ─── 规则指令 ────────────────────────────────────────────────

/// `.冲刺 3`、`.冲刺3`：返回最长的匹配名称与其后的参数。英文名称后面不能紧跟字母。
template <class Names>
static std::optional<std::pair<std::string, std::string>> matchRuleCommand(const std::string& cmd, const Names& names) {
    const auto lower = toLower(cmd);
    std::optional<std::pair<std::string, std::string>> best;
    for (const auto& name : names) {
        const auto key = toLower(name);
        if (key.empty() || !lower.starts_with(key) || (best && best->first.size() >= name.size())) continue;
        const auto letter = [](unsigned char c) { return c < 0x80 && std::isalpha(c); };
        if (lower.size() > key.size() && letter(lower[key.size()]) && letter(key.back())) continue;
        best = {name, trim(cmd.substr(key.size()))};
    }
    return best;
}
static std::vector<std::string> keysOf(const auto& map) {
    std::vector<std::string> keys;
    for (const auto& [name, unused] : map) keys.push_back(name);
    return keys;
}
static bool commandDisabledBy(const rule_pack::Rule& rule, const std::string& cmd) {
    const auto word = toLower(splitCommand(cmd).first);
    return std::any_of(rule.disabled.begin(), rule.disabled.end(), [&](const std::string& name) {
        if (!word.starts_with(name)) return false;
        size_t end = name.size();
        if (name == "ra" || name == "rc") while (end < word.size() && std::strchr("hbp", word[end])) ++end;   // .rah、.rab
        return end >= word.size() || static_cast<unsigned char>(word[end]) >= 0x80 || !std::isalpha(static_cast<unsigned char>(word[end]));
    });
}
std::string runRuleCommand(Locale loc, const Message& msg, const std::string& name, const rule_pack::Command& command, const std::string& arg) {
    s_replyCat = "plugin";
    if (command.script.empty()) {
        if (auto out = renderCustomCmd(command.output, msg, arg)) return *out;
        return ruleScriptError(loc, name, i18n_.tr(loc, "rule.output_error"));
    }
    auto bindings = scriptBindings(msg, arg);
    const auto run = runTemplate(msg, command.script, bindings);
    if (!run.ok) return ruleScriptError(loc, name, run.error);
    if (!applyScriptWrites(msg, bindings)) return i18n_.tr(loc, "card.locked_w");
    return trim(run.detail);
}
/// 目前规则自带的插件指令优先于同名的内置指令，管理类指令除外。
/// 返回「指令名 参数」；@p body 不是这类指令时返回空。
std::string rulePluginCommand(const Message& msg, const std::string& body) const {
    if (!rulePluginLookup_) return {};
    const auto rule = activeRule(msg);
    if (!rule) return {};
    std::vector<std::string> files;
    {
        std::shared_lock<std::shared_mutex> lock(rulesLock());
        const auto* entry = findRuleUnlocked(rule->name);
        if (!entry) return {};
        if (!entry->plugin.empty()) files.push_back(entry->plugin);
        if (!entry->bundle.empty()) for (const auto& bundle : rulePackBundles()) if (bundle.folder == entry->bundle)
            for (const auto& id : bundle.pluginIds) if (id.starts_with("js:")) files.push_back(id.substr(3));
    }
    if (files.empty()) return {};
    const auto word = body.substr(0, body.find_first_of(" \t\r\n"));
    const auto name = rulePluginLookup_(msg, word, files);
    if (name.empty() || rule_pack::protectedCommand(name) || name.size() < plugin_command_priority::coreCommandPrefix(word).size()) return {};
    return trim(name + " " + trim(body.substr(name.size())));
}
/// 规则的指令层。返回空时继续处理 @p cmd（可能已按别名改写）；返回空字符串表示被规则停用。
std::optional<std::string> ruleCommandLayer(Locale loc, const Message& msg, std::string& cmd) {
    const auto rule = activeRule(msg);
    if (!rule || rule_pack::protectedCommand(splitCommand(cmd).first)) return std::nullopt;
    const auto custom = groupFeatureEnabled(msg, "plugin") ? matchRuleCommand(cmd, keysOf(rule->commands)) : std::nullopt;
    const auto alias = matchRuleCommand(cmd, keysOf(rule->commandAlias));
    if (custom && (!alias || custom->first.size() >= alias->first.size()))
        return runRuleCommand(loc, msg, custom->first, rule->commands.at(custom->first), custom->second);
    if (alias) {
        cmd = rule->commandAlias.at(alias->first) + (alias->second.empty() ? "" : " " + alias->second);
        // 别名也可以指向规则自己的指令。
        if (groupFeatureEnabled(msg, "plugin"))
            if (const auto target = matchRuleCommand(cmd, keysOf(rule->commands)))
                return runRuleCommand(loc, msg, target->first, rule->commands.at(target->first), target->second);
    }
    if (rule->check.custom())
        if (const auto check = matchRuleCommand(cmd, rule->check.commands)) { cmd = "ra " + check->second; return std::nullopt; }
    if (commandDisabledBy(*rule, cmd)) return std::string();
    return std::nullopt;
}

/// `.help <规则名>`：规则的概况与指令。
std::string ruleOverview(Locale loc, const rule_pack::Rule& rule) const {
    const auto prefixes = commandPrefixes();
    const std::string prefix = prefixes.empty() ? "." : prefixes.front();
    std::string out = i18n_.tr(loc, "rule.overview.title", {{"name", rule.fullName}, {"version", rule.version.empty() ? "" : " v" + rule.version},
        {"author", rule.author.empty() ? "" : i18n_.tr(loc, "rule.overview.author", {{"author", rule.author}})}});
    if (!rule.description.empty()) out += "\n" + rule.description;
    if (rule.check.custom()) out += "\n" + prefix + i18n_.tr(loc, "rule.overview.check", {{"cmd", rule.check.commands.empty() ? "ra" : rule.check.commands.front()}, {"dice", rule.check.dice}});
    size_t shown = 0;
    for (const auto& [name, command] : rule.commands) {
        if (++shown > 20) { out += "\n…"; break; }
        const auto line = command.help.substr(0, command.help.find('\n'));
        out += "\n" + prefix + name + (line.empty() ? "" : " // " + line);
    }
    if (!rule.create.empty()) out += "\n" + prefix + i18n_.tr(loc, "rule.overview.create");
    return out;
}

// ─── .set 规则切换 ───────────────────────────────────────────

std::string selectRule(Locale loc, const Message& msg, const RuleEntry& entry) {
    if (msg.type != MessageType::kPrivate && !senderIsGroupAdmin(msg)) return i18n_.tr(loc, "fun.set.no_perm");
    const auto& rule = *entry.rule;
    setRuleSetting(msg, "ruleSystem", rule.name);
    if (msg.type != MessageType::kPrivate) {
        const bool dnd = !rule.check.custom() && (dndSystem(rule.name) || std::any_of(rule.keys.begin(), rule.keys.end(), [](const auto& key) { return dndSystem(key); }));
        setGroupSetting(msg, "dndMode", dnd ? "1" : "0");
        if (rule.diceSides > 0) setGroupSetting(msg, "groupDefaultDice", std::to_string(rule.diceSides));
    }
    std::string out = i18n_.tr(loc, msg.type == MessageType::kPrivate ? "rule.set.personal" : "fun.set.rule", {{"nick", displayName(msg)}, {"name", rule.fullName},
        {"sides", std::to_string(rule.diceSides > 0 ? rule.diceSides : 100)}});
    if (!rule.tip.empty()) out += "\n" + rule.tip;
    const auto prefixes = commandPrefixes();
    const std::string prefix = prefixes.empty() ? "." : prefixes.front();
    if (rule.check.custom() || !rule.commands.empty())
        out += "\n" + i18n_.tr(loc, "rule.set.help", {{"cmd", prefix + "help " + (rule.keys.empty() ? rule.name : rule.keys.front())}});
    return out;
}
std::string leaveRule(Locale loc, const Message& msg) {
    if (msg.type != MessageType::kPrivate && !senderIsGroupAdmin(msg)) return i18n_.tr(loc, "fun.set.no_perm");
    setRuleSetting(msg, "ruleSystem", "");
    if (msg.type != MessageType::kPrivate) for (const char* key : {"dndMode", "groupDefaultDice"}) setGroupSetting(msg, key, "");
    const auto rule = loadRule(msg);
    return i18n_.tr(loc, "rule.set.off", {{"name", rule ? rule->fullName : "Call of Cthulhu 7"}});
}
std::string listRules(Locale loc, const Message& msg) const {
    const auto active = activeRule(msg);
    const bool dnd = dndModeOn(msg);
    std::vector<std::shared_ptr<const rule_pack::Rule>> rules;
    { std::shared_lock<std::shared_mutex> lock(rulesLock());
      for (const auto& entry : ruleEntries()) if (!entry.rule->keys.empty()) rules.push_back(entry.rule); }
    std::string list;
    bool listedDnd = false;
    for (const auto& rule : rules) {
        listedDnd = listedDnd || std::any_of(rule->keys.begin(), rule->keys.end(), [](const auto& key) { return dndSystem(key); });
        const bool current = !dnd && active && active->name == rule->name;
        list += (list.empty() ? "" : "\n") + std::string(current ? "★ " : "　") + rule->keys.front() + " — " + rule->fullName;
    }
    if (!listedDnd) list += (list.empty() ? "" : "\n") + std::string(dnd ? "★ " : "　") + "dnd5e — Dungeons & Dragons 5e";
    const auto selected = ruleSetting(msg, "ruleSystem");
    return i18n_.tr(loc, "fun.set.list", {{"list", list}, {"active", selected.empty() ? i18n_.tr(loc, "fun.set.none", {}) : selected}});
}

// ─── .setrule 本群的规则修改 ─────────────────────────────────

/// 导出的规则：所选规则加上本群的修改。沿用内置规则时只写出修改的部分。
static bool sendRuleFile(IAdapter& adapter, const Message& msg, const std::string& file, const std::string& body) {
    std::string path;
    try {
        std::filesystem::create_directories("data/temp");
        path = u8str(std::filesystem::absolute(std::filesystem::path("data/temp") / std::filesystem::u8path(file)));
        std::ofstream(std::filesystem::u8path(path), std::ios::binary) << body;
    } catch (...) { return false; }
    adapter.uploadGroupFile(msg.targetId, file, body, path);
    return true;
}
json exportedRule(const Message& msg, const std::string& name) const {
    auto overlay = ruleOverlay(msg);
    json base = json::object();
    std::string selected = selectedRule(msg);
    if (selected.empty()) selected = defaultRule().empty() ? "coc7" : defaultRule();
    if (const auto pack = overlay.find("__pack"); pack != overlay.end()) base = *pack;
    else if (const auto entry = findRule(selected); entry && toLower(entry->rule->name) != "coc7" && entry->pack) base = *entry->pack;
    else base["extends"] = "coc7";
    overlay.erase("__pack");
    base = rule_pack::merge(std::move(base), overlay);
    if (!name.empty()) { base["name"] = name; base["fullName"] = name; }
    if (base.value("name", std::string()).empty()) base["name"] = "house";
    if (!base.contains("set") || !base["set"].is_object() || !base["set"].contains("keys") || base["set"]["keys"].empty() || !name.empty())
        base["set"]["keys"] = json::array({toLower(base["name"].get<std::string>())});
    return base;
}
std::optional<std::string> tryHandleSetrule(Locale loc, const Message& msg, const std::string& cmd) {
    if (!toLower(cmd).starts_with("setrule")) return std::nullopt;
    const auto args = command_spacing::subcommand(trim(cmd.substr(7)), {"def", "alias", "cmd", "del", "clr", "export", "import", "show"});
    auto [verb, rest] = splitCommand(args);
    verb = toLower(verb);
    rest = trim(rest);
    const std::string usage = i18n_.tr(loc, "help.topic.setrule");
    auto overlay = ruleOverlay(msg);
    constexpr size_t kMaxOverlay = 128 * 1024;
    const auto save = [&](const json& value, const std::string& reply) {
        const auto text = value.empty() ? std::string() : value.dump(-1, ' ', false, json::error_handler_t::replace);
        if (text.size() > kMaxOverlay) return i18n_.tr(loc, "rule.custom.too_large");
        setRuleSetting(msg, "ruleOverlay", text);
        return reply;
    };
    if (verb.empty() || verb == "show") {
        std::string list;
        const auto line = [&](const std::string& text) { list += "\n" + text; };
        if (const auto pack = overlay.find("__pack"); pack != overlay.end() && pack->is_object())
            line(i18n_.tr(loc, "rule.custom.pack", {{"name", pack->value("fullName", pack->value("name", std::string()))}}));
        if (overlay.contains("attributes")) for (const auto& item : overlay["attributes"]) {
            const auto name = item.value("name", std::string());
            if (item.contains("value")) line(name + "=" + (item["value"].is_string() ? item["value"].get<std::string>() : item["value"].dump()));
            if (item.contains("alias")) { std::string names; for (const auto& each : item["alias"]) names += (names.empty() ? "" : "、") + each.get<std::string>(); line(name + "：" + names); }
        }
        if (overlay.contains("commands") && overlay["commands"].contains("add")) for (const auto& [name, unused] : overlay["commands"]["add"].items()) line("." + name);
        const auto rule = activeRule(msg);
        const auto title = i18n_.tr(loc, "rule.custom.title", {{"name", dndModeOn(msg) ? "Dungeons & Dragons 5e" : rule ? rule->fullName : "Call of Cthulhu 7"}});
        return title + (list.empty() ? "\n" + i18n_.tr(loc, "rule.custom.empty") : list) + "\n" + usage;
    }
    if (verb == "export") {
        const auto pack = exportedRule(msg, rest);
        const auto code = rule_pack::encodeShare(pack);
        if (code.empty()) return i18n_.tr(loc, "rule.custom.too_large");
        if (code.size() > 3000) {   // 一条消息放不下，改发文件
            if (auto adapter = msg.type == MessageType::kPrivate ? nullptr : adapters_.getAdapter(msg.adapterId)) {
                const auto file = pack["name"].get<std::string>() + ".json";
                if (sendRuleFile(*adapter, msg, file, pack.dump(2))) return i18n_.tr(loc, "rule.custom.exported_file", {{"file", file}});
            }
            return i18n_.tr(loc, "rule.custom.too_large");
        }
        return i18n_.tr(loc, "rule.custom.exported", {{"name", pack.value("fullName", pack["name"].get<std::string>())}}) + "\n" + code;
    }
    if (msg.type != MessageType::kPrivate && !senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
    if (verb == "clr" || verb == "clear" || verb == "off") return save(json::object(), i18n_.tr(loc, "rule.custom.cleared"));
    if (verb == "import") {
        auto pack = rule_pack::decodeShare(rest);
        if (!pack && rest.starts_with("{")) if (auto parsed = json::parse(rest, nullptr, false); parsed.is_object()) pack = std::move(parsed);
        if (!pack || !rule_pack::looksLikePack(*pack)) return i18n_.tr(loc, "rule.custom.bad_code");
        const auto rule = parseRule(*pack);
        const auto reply = save(json{{"__pack", *pack}}, i18n_.tr(loc, "rule.custom.imported", {{"name", rule.fullName}, {"commands", std::to_string(rule.commands.size())},
            {"attributes", std::to_string(rule.attributes.size())}}));
        if (rule.diceSides > 0 && msg.type != MessageType::kPrivate && ruleSetting(msg, "ruleOverlay").size() > 2) {
            setGroupSetting(msg, "groupDefaultDice", std::to_string(rule.diceSides));
            if (rule.check.custom()) setGroupSetting(msg, "dndMode", "0");
        }
        return reply;
    }
    const auto attribute = [&](const std::string& name) -> json& {
        auto& list = overlay["attributes"];
        if (!list.is_array()) list = json::array();
        for (auto& item : list) if (item.value("name", std::string()) == name) return item;
        list.push_back({{"name", name}});
        return list.back();
    };
    if (verb == "def" || verb == "alias") {
        // 侦查=40 闪避=敏捷/2；同义词用逗号或顿号隔开。
        std::string changed;
        std::istringstream words(rest);
        for (std::string word; words >> word;) {
            size_t mark = word.find('='), width = 1;
            if (const auto wide = word.find("＝"); wide != std::string::npos && wide < mark) { mark = wide; width = std::strlen("＝"); }
            if (mark == std::string::npos || mark == 0 || mark + width >= word.size()) return usage;
            const auto name = CharacterCardStore::canonical(word.substr(0, mark)), value = word.substr(mark + width);
            if (verb == "def") {
                if (value.size() > 200) return usage;
                const size_t sign = value[0] == '-' ? 1 : 0;
                if (isAllDigits(value.substr(sign)) && value.size() < 10 && value.size() > sign) attribute(name)["value"] = parseIntOr(value, 0);
                else {
                    if (!model_formula::supported(value) && !scriptFormula(msg, value)) return i18n_.tr(loc, "rule.custom.bad_formula", {{"expr", value}});
                    attribute(name)["value"] = value;
                }
            } else {
                std::string names = value;
                for (const std::string mark2 : {"，", "、"}) for (size_t at; (at = names.find(mark2)) != std::string::npos;) names.replace(at, mark2.size(), ",");
                auto& item = attribute(name);
                std::vector<std::string> all;
                if (const auto rule = activeRule(msg)) if (const auto* own = rule->attribute(name)) all = own->alias;
                std::istringstream parts(names);
                for (std::string each; std::getline(parts, each, ',');)
                    if (!(each = trim(each)).empty() && std::find(all.begin(), all.end(), each) == all.end()) all.push_back(each);
                item["alias"] = all;
            }
            changed += (changed.empty() ? "" : "　") + name + (verb == "def" ? "=" : "：") + value;
        }
        if (changed.empty()) return usage;
        return save(overlay, i18n_.tr(loc, "rule.custom.saved", {{"item", changed}}));
    }
    if (verb == "cmd") {
        const auto [name, body] = splitCommand(rest);
        const auto script = trim(body);
        if (name.empty() || script.empty()) return usage;
        if (rule_pack::protectedCommand(name) || name.size() > 60) return i18n_.tr(loc, "rule.custom.reserved", {{"cmd", name}});
        overlay["commands"]["add"][name] = {{"script", script}};
        return save(overlay, i18n_.tr(loc, "rule.custom.saved", {{"item", "." + name}}));
    }
    if (verb == "del") {
        const auto name = rest.starts_with(".") ? rest.substr(1) : rest;
        const auto canonical = CharacterCardStore::canonical(name);
        bool found = false;
        if (overlay.contains("attributes")) {
            auto& list = overlay["attributes"];
            for (auto it = list.begin(); it != list.end();)
                if (it->value("name", std::string()) == canonical) { it = list.erase(it); found = true; } else ++it;
            if (list.empty()) overlay.erase("attributes");
        }
        if (overlay.contains("commands") && overlay["commands"].contains("add") && overlay["commands"]["add"].erase(name)) {
            found = true;
            if (overlay["commands"]["add"].empty()) overlay["commands"].erase("add");
            if (overlay["commands"].empty()) overlay.erase("commands");
        }
        if (!found) return i18n_.tr(loc, "rule.custom.not_found", {{"item", rest}});
        return save(overlay, i18n_.tr(loc, "rule.custom.deleted", {{"item", rest}}));
    }
    return usage;
}

// ─── 编辑器试运行 ────────────────────────────────────────────

struct RuleTestResult {
    bool matched = false;
    std::string reply, status, error;       // status：空 / disabled / render_fail
    std::map<std::string, int> changes;     // 脚本修改的属性
};
/// 用未保存的规则执行一条指令，不读写人物卡和群设置。
RuleTestResult testRulePack(Locale loc, const json& pack, const std::string& command, const std::map<std::string, int>& attributes, const std::string& nick) {
    RuleTestResult out;
    std::shared_ptr<const rule_pack::Rule> rule;
    { std::shared_lock<std::shared_mutex> lock(rulesLock());
      rule = std::make_shared<const rule_pack::Rule>(parseRule(resolveRuleUnlocked(pack))); }
    Message msg;
    msg.platform = "ruletest";
    msg.type = MessageType::kGroup;
    msg.senderId = "__ruletest__";
    msg.senderName = nick.empty() ? "希亚" : nick;
    msg.targetId = "__ruletestgrp__";
    std::map<std::string, int> sample;
    std::optional<I18n::TextScope> texts;
    if (!rule->texts.empty()) texts.emplace(rule->texts);
    rule_scope::Guard guard(rule_scope::Frame{ruleScopeKey(msg), rule, &sample});
    for (const auto& [name, value] : attributes) sample[CharacterCardStore::canonical(name)] = value;
    const auto before = sample;
    std::string cmd = stripPrefix(trim(command));
    msg.content = command;
    if (cmd.empty()) return out;
    s_ruleError.clear();
    auto reply = ruleCommandLayer(loc, msg, cmd);
    if (reply && reply->empty()) { out.matched = true; out.status = "disabled"; return out; }
    if (!reply) reply = tryHandleCheck(loc, msg, cmd, msg);
    if (!reply) reply = tryHandleBP(loc, msg, cmd);
    const auto [word, rest] = splitCommand(cmd);
    const auto name = toLower(word);
    if (!reply && (name == "st" || name == "pc")) {
        std::vector<card_sheet::Item> items;
        appendNumericSheet(items, sample, sheetMaxima(sample, &msg, msg.senderId, cardScope(msg)));
        reply = showStSheet(loc, displayName(msg), std::move(items));
    }
    if (!reply && name == "sn" && !rule->nameCards.empty()) reply = renderNameCard(msg, trim(rest));
    if (!reply && name == "help") if (const auto entry = selectHelpExact(toLower(trim(rest)), msg, loc)) reply = renderSelectedHelp(*entry, msg, loc);
    if (!reply && name == "rules") reply = handleRules(loc, rest, msg);
    if (!reply) reply = tryHandleDraw(loc, msg, cmd);
    if (!reply) return out;
    out.matched = true;
    out.reply = applySelf(msg, *reply);
    if (!s_ruleError.empty()) { out.status = "render_fail"; out.error = s_ruleError; }
    for (const auto& [key, value] : sample) if (const auto old = before.find(key); old == before.end() || old->second != value) out.changes[key] = value;
    return out;
}
