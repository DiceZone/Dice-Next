// Included inside CommandRouter: .ri / .init 先攻列表与回合。

static constexpr size_t kInitiativeUnits = 100;

json loadInit(const Message& msg) const {
    std::string s = getGroupSetting(msg, "init");
    if (!s.empty()) try { auto j = json::parse(s); if (j.is_array()) return j; } catch (...) {}
    return json::array();
}
void saveInit(const Message& msg, const json& list) { setGroupSetting(msg, "init", list.dump()); }

/// 当前回合。还没有推进过回合时 current 为空，轮到的是列表第一位。
struct InitTurn { int round = 1; std::string current; };
InitTurn loadInitTurn(const Message& msg) const {
    InitTurn turn;
    try {
        const auto saved = json::parse(getGroupSetting(msg, "init_turn"));
        turn.round = (std::max)(1, saved.value("round", 1));
        turn.current = saved.value("current", std::string());
    } catch (...) {}
    return turn;
}
void saveInitTurn(const Message& msg, const InitTurn& turn) {
    setGroupSetting(msg, "init_turn", json{{"round", turn.round}, {"current", turn.current}}.dump());
}

/// 先攻从高到低；相同时先加入的在前。
static std::vector<json> initOrder(const json& list) {
    std::vector<json> order(list.begin(), list.end());
    std::stable_sort(order.begin(), order.end(), [](const json& a, const json& b) { return a.value("val", 0) > b.value("val", 0); });
    return order;
}
static size_t initIndex(const std::vector<json>& order, const std::string& name) {
    for (size_t i = 0; i < order.size(); ++i) if (order[i].value("name", "") == name) return i;
    return order.size();
}

static std::vector<std::string> splitUnits(const std::string& text, const std::vector<std::string_view>& marks) {
    std::vector<std::string> parts{""};
    for (size_t p = 0; p < text.size();) {
        const auto mark = std::find_if(marks.begin(), marks.end(), [&](std::string_view m) { return text.compare(p, m.size(), m) == 0; });
        if (mark == marks.end()) { parts.back() += text[p++]; continue; }
        parts.emplace_back();
        p += mark->size();
    }
    for (auto& part : parts) part = trim(part);
    return parts;
}

/// 「龙+8」「狼 -1」：没有写在前面的调整值时，从名字末尾取出。
static void takeTrailingModifier(legacy_args::Initiative& unit) {
    if (unit.expression != "1d20") return;
    const size_t sign = unit.name.find_last_not_of("0123456789dD+-");
    if (sign == std::string::npos) return;
    size_t p = unit.name.find_first_of("+-", sign + 1);
    if (p == std::string::npos || p + 1 == unit.name.size()) return;
    if (unit.name[p] == '-' && unit.name[p - 1] != ' ') return;   // 「哥布林-2」是名字
    unit.expression += legacy_args::initiativeDice(unit.name.substr(p));
    unit.name = trim(unit.name.substr(0, p));
}

legacy_args::Initiative parseInitiative(const Message& msg, std::string text) const {
    text = trim(text);
    if (!text.empty() && text[0] == '=') text = trim(text.substr(1));   // =10 希亚
    // 「优势+2 希亚」：掷两颗 D20 取高（劣势取低）。内置表达式单独使用时没有这种写法。
    const char* keep = nullptr;
    if (expressionOrder(msg) != std::vector<std::string>{"dicenext"})
        keep = text.starts_with("优势") || text.starts_with("優勢") ? "kh1"
             : text.starts_with("劣势") || text.starts_with("劣勢") ? "kl1" : nullptr;
    auto unit = legacy_args::initiative(keep ? text.substr(6) : text);
    takeTrailingModifier(unit);
    if (keep && unit.expression.starts_with("1d20"))
        unit.expression = std::string("2d20") + keep + unit.expression.substr(4);
    return unit;
}

static void putInit(json& list, const json& unit) {
    for (auto& entry : list) if (entry.value("name", "") == unit.value("name", "")) { entry.update(unit); return; }
    list.push_back(unit);
}

std::string handleRi(Locale loc, const std::string& args, const Message& msg) {
    if (!groupFeatureEnabled(msg, "roll")) return std::string();
    if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "init.group_only");
    auto parts = splitUnits(args, {",", "，", ";", "；", "\n"});
    if (parts.size() > 1) std::erase(parts, "");
    if (parts.empty()) parts.push_back("");

    json list = loadInit(msg);
    std::string detail, lastTotal, single;
    int total = 0;
    bool numbered = false;
    // Do not persist any entries until every roll succeeds.
    for (const auto& part : parts) {
        auto parsed = parseInitiative(msg, part);
        std::string owner;
        if (parsed.name.empty()) {
            owner = atTarget(msg);
            if (owner.empty()) { owner = msg.senderId; parsed.name = displayNameRaw(msg); }
            else parsed.name = personNameOf(msg, owner);
        }
        auto count = rollFor(msg, parsed.count, 20);
        if (!count.ok()) return rollError(loc, count.error);
        if (count.modifiedTotal <= 0) return i18n_.tr(loc, "init.count_err");
        if (count.modifiedTotal > 10) return i18n_.tr(loc, "init.count_exceeded", {{"max", "10"}});
        if (single.empty()) single = parsed.name;
        numbered |= parsed.multiple;
        for (int no = 1; no <= count.modifiedTotal; ++no) {
            auto result = rollFor(msg, parsed.expression, 20);
            if (!result.ok()) return rollError(loc, result.error);
            lastTotal = std::to_string(result.modifiedTotal);
            const auto name = parsed.name + (parsed.multiple ? std::to_string(no) : "");
            putInit(list, {{"name", name}, {"val", result.modifiedTotal}, {"expr", parsed.expression}, {"uid", owner}});
            const auto trace = result.detail.empty() ? parsed.expression + "=" + lastTotal : result.detail;
            ++total;
            if (parsed.multiple || parts.size() > 1) detail += "\n" + std::to_string(total) + ". " + name + " " + trace;
            else detail = trace;
        }
    }
    if (list.size() > kInitiativeUnits) return i18n_.tr(loc, "init.count_exceeded", {{"max", std::to_string(kInitiativeUnits)}});
    saveInit(msg, list);
    s_replyCat = "roll";
    if (parts.size() > 1) return i18n_.tr(loc, "init.rolled_batch", {{"count", std::to_string(total)}, {"detail", detail}});
    if (numbered)
        return i18n_.tr(loc, "init.rolled_multi", {{"base", single}, {"count", std::to_string(total)}, {"detail", detail}});
    return i18n_.tr(loc, "init.rolled", {{"name", single}, {"roll", detail}, {"total", lastTotal}});
}

/// 轮到的人；由玩家自己加入的先攻会 @ 该玩家。
static std::string initLabel(const json& unit, bool mention) {
    const auto uid = unit.value("uid", std::string());
    return unit.value("name", "") + (mention && !uid.empty() ? " [CQ:at,qq=" + uid + "]" : "");
}

std::string initListText(Locale loc, const Message& msg, const json& list) const {
    const auto order = initOrder(list);
    const auto turn = loadInitTurn(msg);
    const size_t current = turn.current.empty() ? order.size() : initIndex(order, turn.current);
    std::string out;
    for (size_t i = 0; i < order.size(); ++i)
        out += (i ? "\n" : "") + std::to_string(i + 1) + ". " + order[i].value("name", "") + ": "
            + std::to_string(order[i].value("val", 0)) + (i == current ? " ◀" : "");
    auto text = i18n_.tr(loc, "init.list", {{"list", out}});
    if (current < order.size())
        text += "\n" + i18n_.tr(loc, "init.turn", {{"round", std::to_string(turn.round)}, {"name", order[current].value("name", "")}});
    return text;
}

std::string removeInit(Locale loc, const Message& msg, const std::string& text) {
    json list = loadInit(msg);
    const auto order = initOrder(list);
    std::vector<std::string> names{text};
    if (initIndex(order, text) == order.size()) names = splitUnits(text, {",", "，", ";", "；", "、", " ", "\n"});
    std::erase(names, "");
    if (names.empty()) return i18n_.tr(loc, "init.del_usage");
    std::string removed, missing;
    std::set<std::string> gone;
    for (const auto& name : names) {
        const bool found = initIndex(order, name) < order.size();
        auto& line = found ? removed : missing;
        line += (line.empty() ? "" : "、") + name;
        if (found) gone.insert(name);
    }
    if (gone.empty()) return i18n_.tr(loc, "init.missing", {{"name", missing}});

    json rest = json::array();
    for (const auto& unit : list) if (!gone.count(unit.value("name", ""))) rest.push_back(unit);
    saveInit(msg, rest);
    std::string out = i18n_.tr(loc, "init.removed", {{"name", removed}});
    if (!missing.empty()) out += "\n" + i18n_.tr(loc, "init.missing", {{"name", missing}});
    auto turn = loadInitTurn(msg);
    if (turn.current.empty() || !gone.count(turn.current)) return out;
    // 移除的是当前单位：顺延到它后面的第一个单位。
    size_t next = initIndex(order, turn.current);
    while (next < order.size() && gone.count(order[next].value("name", ""))) ++next;
    if (rest.empty()) { setGroupSetting(msg, "init_turn", ""); return out; }
    if (next == order.size()) { ++turn.round; next = 0; while (gone.count(order[next].value("name", ""))) ++next; }
    turn.current = order[next].value("name", "");
    saveInitTurn(msg, turn);
    return out + "\n" + i18n_.tr(loc, "init.turn", {{"round", std::to_string(turn.round)}, {"name", initLabel(order[next], true)}});
}

/// `.init set <名字> <数值或表达式>`，两个参数的先后不限。
std::string setInit(Locale loc, const Message& msg, const std::string& text) {
    const auto looksRoll = [](const std::string& s) {
        return !s.empty() && s.find_first_of("0123456789") != std::string::npos
            && s.find_first_not_of("0123456789dDkKhHlL+-*/()=") == std::string::npos;
    };
    const auto last = text.find_last_of(' ');
    if (last == std::string::npos) return i18n_.tr(loc, "init.set_usage");
    std::string name = trim(text.substr(0, last)), expression = text.substr(last + 1);
    if (!looksRoll(expression)) {
        const auto first = text.find(' ');
        expression = text.substr(0, first);
        name = trim(text.substr(first + 1));
    }
    if (!looksRoll(expression) || name.empty()) return i18n_.tr(loc, "init.set_usage");
    if (expression[0] == '=') expression.erase(0, 1);
    else if (expression[0] == '+' || expression[0] == '-') expression = "1d20" + expression;
    const auto result = rollFor(msg, expression, 20);
    if (!result.ok()) return rollError(loc, result.error);
    json list = loadInit(msg);
    if (list.size() >= kInitiativeUnits) return i18n_.tr(loc, "init.count_exceeded", {{"max", std::to_string(kInitiativeUnits)}});
    putInit(list, {{"name", name}, {"val", result.modifiedTotal}, {"expr", expression}});
    saveInit(msg, list);
    return i18n_.tr(loc, "init.set", {{"name", name}, {"value", std::to_string(result.modifiedTotal)}});
}

std::string nextInit(Locale loc, const Message& msg) {
    const auto order = initOrder(loadInit(msg));
    if (order.empty()) return i18n_.tr(loc, "init.empty");
    auto turn = loadInitTurn(msg);
    size_t at = turn.current.empty() ? 0 : initIndex(order, turn.current);
    if (at == order.size()) at = 0;
    const auto ended = order[at].value("name", "");
    if (++at == order.size()) { at = 0; ++turn.round; }
    turn.current = order[at].value("name", "");
    saveInitTurn(msg, turn);
    return i18n_.tr(loc, "init.ended", {{"name", ended}}) + "\n"
        + i18n_.tr(loc, "init.turn", {{"round", std::to_string(turn.round)}, {"name", initLabel(order[at], true)}});
}

/// 按各单位加入时的表达式重新掷先攻，回合从头开始。
std::string rerollInit(Locale loc, const Message& msg) {
    json list = loadInit(msg);
    if (list.empty()) return i18n_.tr(loc, "init.empty");
    for (auto& unit : list) {
        const auto result = rollFor(msg, unit.value("expr", std::string("1d20")), 20);
        if (!result.ok()) return rollError(loc, result.error);
        unit["val"] = result.modifiedTotal;
    }
    saveInit(msg, list);
    setGroupSetting(msg, "init_turn", "");
    return i18n_.tr(loc, "init.reset") + "\n" + initListText(loc, msg, list);
}

std::string handleInit(Locale loc, const std::string& args, const Message& msg) {
    if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "init.group_only");
    const std::string text = trim(args), sub = toLower(text);
    if (sub == "clr" || sub == "clear") {
        setGroupSetting(msg, "init", "");
        setGroupSetting(msg, "init_turn", "");
        return i18n_.tr(loc, "init.cleared");
    }
    if (sub == "end" || sub == "ed" || sub == "next") return nextInit(loc, msg);
    if (sub == "reset") return rerollInit(loc, msg);
    if (sub == "help") return i18n_.tr(loc, "help.topic.ri");
    if (sub.starts_with("del") || sub.starts_with("set")) return sub[0] == 'd' ? removeInit(loc, msg, trim(text.substr(3))) : setInit(loc, msg, trim(text.substr(3)));
    if (sub.starts_with("rm")) return removeInit(loc, msg, trim(text.substr(2)));
    const json list = loadInit(msg);
    if (list.empty()) return i18n_.tr(loc, "init.empty");
    return initListText(loc, msg, list);
}
