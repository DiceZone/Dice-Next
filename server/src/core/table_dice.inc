// Included inside CommandRouter: 不重复骰、抽签、打乱顺序、暗影狂奔、共鸣性怪异、骰池默认值、帮助全文查找。

/// 骰池默认值：`.setww a8k6m9`。
struct PoolRule { int add = 10, line = 8, sides = 10; };
static std::optional<PoolRule> parsePoolRule(const std::string& text) {
    PoolRule rule;
    std::set<char> seen;
    for (size_t p = 0; p < text.size();) {
        if (text[p] == ' ') { ++p; continue; }
        const char part = static_cast<char>(std::tolower(static_cast<unsigned char>(text[p] == 'c' || text[p] == 'C' ? 'k' : text[p])));
        const size_t end = (std::min)(text.find_first_not_of("0123456789", ++p), text.size());
        const int value = parseIntOr(text.substr(p, end - p), 0);
        if (std::string_view("akm").find(part) == std::string_view::npos || end == p || value < 1 || value > 1000 || !seen.insert(part).second) return std::nullopt;
        (part == 'a' ? rule.add : part == 'k' ? rule.line : rule.sides) = value;
        p = end;
    }
    if (seen.empty()) return std::nullopt;
    if (!seen.count('a')) rule.add = rule.sides;
    return rule.add >= 2 && rule.sides >= 2 && rule.add <= rule.sides && rule.line <= rule.sides ? std::optional(rule) : std::nullopt;
}
static std::string poolRuleText(const PoolRule& rule) {
    return "a" + std::to_string(rule.add) + "k" + std::to_string(rule.line) + "m" + std::to_string(rule.sides);
}
std::optional<PoolRule> groupPoolRule(const Message& msg) const {
    return msg.type == MessageType::kPrivate ? std::nullopt : parsePoolRule(getGroupSetting(msg, "poolRule"));
}
std::string setPoolRule(Locale loc, const Message& msg, const std::string& text) {
    if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "fun.set.group_only");
    if (text.empty() || toLower(text) == "show") return i18n_.tr(loc, "dice.pool.rule_show", {{"rule", poolRuleText(groupPoolRule(msg).value_or(PoolRule{}))}});
    if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
    if (const auto verb = toLower(text); verb == "clr" || verb == "clear") {
        setGroupSetting(msg, "poolRule", "");
        return i18n_.tr(loc, "dice.pool.rule_cleared");
    }
    const auto rule = parsePoolRule(text);
    if (!rule) return i18n_.tr(loc, "help.topic.setww");
    setGroupSetting(msg, "poolRule", poolRuleText(*rule));
    return i18n_.tr(loc, "dice.pool.rule_set", {{"rule", poolRuleText(*rule)}});
}
std::optional<std::string> tryHandleSetww(Locale loc, const Message& msg, const std::string& cmd) {
    return toLower(cmd).starts_with("setww") ? std::optional(setPoolRule(loc, msg, trim(cmd.substr(5)))) : std::nullopt;
}

int die(int sides) { return (std::clamp)(engine_.roll("1d" + std::to_string(sides)).modifiedTotal, 1, sides); }

/// 从 1～@p face 里取 @p count 个不同的数，顺序随机。
std::vector<int> distinctDice(int count, int face) {
    std::vector<int> all(static_cast<size_t>(face));
    for (int i = 0; i < face; ++i) all[static_cast<size_t>(i)] = i + 1;
    for (int i = 0; i < count; ++i) std::swap(all[static_cast<size_t>(i)], all[static_cast<size_t>(i + die(face - i) - 1)]);
    all.resize(static_cast<size_t>(count));
    return all;
}

struct DistinctSpec { int count = 1, face = 100; std::string name; bool valid = true; };
/// `3#10 原因`、`3# d10 原因`、`10 3# 原因`；没有写面数时使用默认骰。
DistinctSpec parseDistinct(const Message& msg, const std::string& text) const {
    DistinctSpec spec;
    spec.face = (std::max)(1, pluginDiceSides(msg)[2]);
    std::string spaced;
    for (const char c : text) { spaced += c; if (c == '#') spaced += ' '; }
    std::istringstream words(spaced);
    bool counted = false, faced = false;
    for (std::string word; words >> word;) {
        const auto digits = toLower(word).starts_with("d") ? word.substr(1) : word;
        if (!counted && word.size() > 1 && word.back() == '#' && isAllDigits(word.substr(0, word.size() - 1))) {
            spec.count = parseIntOr(word, 0); counted = true;
        } else if (!faced && spec.name.empty() && isAllDigits(digits)) {
            spec.face = parseIntOr(digits, 0); faced = true;
        } else spec.name += (spec.name.empty() ? "" : " ") + word;
    }
    spec.valid = spec.count >= 1 && spec.face >= 1 && spec.face <= 100000 && spec.count <= spec.face;
    return spec;
}

void saveLots(const Message& msg, const DistinctSpec& spec, const std::vector<int>& pool) {
    if (msg.type != MessageType::kPrivate) setGroupSetting(msg, "lots", json{{"name", spec.name}, {"face", spec.face}, {"pool", pool}}.dump());
}

std::string handleDistinctRoll(Locale loc, const std::string& args, const Message& msg) {
    const auto spec = parseDistinct(msg, args);
    if (args.empty()) return i18n_.tr(loc, "help.topic.jsr");
    if (!spec.valid || spec.count > 100) return i18n_.tr(loc, "fun.jsr.invalid", {{"count", std::to_string(spec.count)}, {"face", std::to_string(spec.face)}});
    auto pool = distinctDice(spec.count, spec.face);
    std::string values;
    for (const int value : pool) values += (values.empty() ? "" : ", ") + std::to_string(value);
    for (size_t i = pool.size(); i > 1; --i) std::swap(pool[i - 1], pool[static_cast<size_t>(die(static_cast<int>(i)) - 1)]);
    saveLots(msg, spec, pool);
    recordDiceSamples(msg, spec.face, pool);
    return rollReply(loc, msg, spec.name, {std::to_string(spec.count) + "#D" + std::to_string(spec.face) + "=" + values});
}

std::string handleLots(Locale loc, const std::string& args, const Message& msg, bool hidden) {
    if (msg.type == MessageType::kPrivate) return i18n_.tr(loc, "fun.set.group_only");
    const auto [verb, rest] = splitCommand(trim(args));
    if (toLower(verb) == "new") {
        const auto spec = parseDistinct(msg, rest);
        if (!spec.valid || spec.count > 1000) return i18n_.tr(loc, "fun.jsr.invalid", {{"count", std::to_string(spec.count)}, {"face", std::to_string(spec.face)}});
        saveLots(msg, spec, distinctDice(spec.count, spec.face));
        return i18n_.tr(loc, "fun.drl.created", {{"name", spec.name.empty() ? "D" + std::to_string(spec.face) : spec.name}, {"face", std::to_string(spec.face)}, {"count", std::to_string(spec.count)}});
    }
    if (!verb.empty()) return i18n_.tr(loc, "help.topic.drl");
    json lots;
    try { lots = json::parse(getGroupSetting(msg, "lots")); } catch (...) {}
    if (!lots.is_object() || !lots.contains("pool")) return i18n_.tr(loc, "fun.drl.none");
    auto pool = lots["pool"].get<std::vector<int>>();
    if (pool.empty()) return i18n_.tr(loc, "fun.drl.finished");
    const int value = pool.back();
    pool.pop_back();
    lots["pool"] = pool;
    setGroupSetting(msg, "lots", lots.dump());
    const auto name = lots.value("name", "");
    const auto reply = i18n_.tr(loc, "fun.drl.drawn", {{"nick", displayName(msg)}, {"name", name.empty() ? "D" + std::to_string(lots.value("face", 0)) : name},
        {"res", std::to_string(value)}, {"left", std::to_string(pool.size())}});
    if (!hidden) return reply;
    sendPrivate(msg, reply, msg);
    return i18n_.tr(loc, "deck.hidden", {{"nick", displayName(msg)}});
}

std::string handleWho(Locale loc, const std::string& args, const Message& msg) {
    std::vector<std::string> names;
    for (const auto& name : splitUnits(args, {" ", "，", ",", "、", "\n"})) if (!name.empty()) names.push_back(name);
    if (names.size() < 2) return i18n_.tr(loc, "help.topic.who");
    if (names.size() > 200) names.resize(200);
    std::string out;
    int number = 0;
    for (const int index : distinctDice(static_cast<int>(names.size()), static_cast<int>(names.size())))
        out += "\n" + std::to_string(++number) + ". " + names[static_cast<size_t>(index - 1)];
    return i18n_.tr(loc, "fun.who.result", {{"nick", displayName(msg)}, {"list", out}});
}

std::string handleShadowrun(Locale loc, const std::string& args, const Message& msg) {
    const auto [word, reason] = splitCommand(trim(args));
    const int count = isAllDigits(word) ? parseIntOr(word, 0) : 0;
    if (count < 1 || count > 200) return i18n_.tr(loc, "help.topic.rsr");
    int hits = 0, ones = 0;
    std::vector<int> values;
    std::string dice;
    for (int i = 0; i < count; ++i) {
        values.push_back(die(6));
        hits += values.back() >= 5;
        ones += values.back() == 1;
        dice += (i ? "," : "") + std::to_string(values.back());
    }
    recordDiceSamples(msg, 6, values);
    const char* note = ones * 2 <= count ? "" : hits ? "fun.rsr.glitch" : "fun.rsr.critical";
    return i18n_.tr(loc, "fun.rsr.result", {{"nick", displayName(msg)}, {"reason", reason}, {"count", std::to_string(count)}, {"dice", dice},
        {"hits", std::to_string(hits)}, {"ones", std::to_string(ones)}, {"note", *note ? "\n" + i18n_.tr(loc, note) : std::string()}});
}

/// 「知力+检索」「6」：由数字与人物卡属性相加减。
std::optional<int> sumOfAttributes(const Message& msg, const std::string& text) {
    int total = 0;
    size_t p = 0;
    bool any = false;
    while (p < text.size()) {
        int sign = 1;
        if (text[p] == '+' || text[p] == '-') { sign = text[p] == '-' ? -1 : 1; ++p; }
        else if (any) return std::nullopt;
        const size_t end = (std::min)(text.find_first_of("+-", p), text.size());
        const auto term = trim(text.substr(p, end - p));
        const auto value = isAllDigits(term) && !term.empty() ? std::optional(parseIntOr(term, 0)) : term.empty() ? std::nullopt : aiGetAttr(msg, term);
        if (!value) return std::nullopt;
        total += sign * *value;
        any = true;
        p = end;
    }
    return any ? std::optional(total) : std::nullopt;
}

/// 共鸣性怪异：技能对应的属性。kind 0 = 技能 + 属性，1 = 属性的一半（进位），2 = 属性。
struct EmokloreSkill { int kind; std::vector<std::string> abilities; };
static const std::map<std::string, EmokloreSkill>& emokloreSkills() {
    static const std::map<std::string, EmokloreSkill> skills = {
        {"检索", {0, {"知力"}}}, {"洞察", {0, {"知力"}}}, {"识路", {0, {"灵巧", "五感"}}}, {"直觉", {0, {"精神", "运势"}}},
        {"鉴定", {0, {"五感", "知力"}}}, {"观察", {0, {"五感"}}}, {"聆听", {0, {"五感"}}}, {"鉴毒", {0, {"五感"}}},
        {"危机察觉", {0, {"五感", "运势"}}}, {"灵感", {0, {"精神", "运势"}}}, {"社交术", {0, {"社会"}}}, {"辩论", {0, {"知力"}}},
        {"心理", {0, {"精神", "知力"}}}, {"魅惑", {0, {"魅力"}}}, {"专业知识", {0, {"知力"}}}, {"万事通", {0, {"五感", "社会"}}},
        {"业界", {0, {"社会", "魅力"}}}, {"速度", {0, {"身体"}}}, {"力量", {0, {"身体"}}}, {"特技动作", {0, {"身体", "灵巧"}}},
        {"潜泳", {0, {"身体"}}}, {"武术", {0, {"身体"}}}, {"奥义", {0, {"身体", "精神", "灵巧"}}}, {"射击", {0, {"灵巧", "五感"}}},
        {"耐久", {0, {"身体"}}}, {"毅力", {0, {"精神"}}}, {"医术", {0, {"灵巧", "知力"}}}, {"技巧", {0, {"灵巧"}}},
        {"艺术", {0, {"灵巧", "精神", "五感"}}}, {"操纵", {0, {"灵巧", "五感", "知力"}}}, {"暗号", {0, {"知力"}}}, {"电脑", {0, {"知力"}}},
        {"隐匿", {0, {"灵巧", "社会", "运势"}}}, {"强运", {0, {"运势"}}}, {"治疗", {1, {"知力"}}}, {"复苏", {1, {"知力", "精神"}}},
        {"调查", {2, {"灵巧"}}}, {"知觉", {2, {"五感"}}}, {"交涉", {2, {"魅力"}}}, {"知识", {2, {"知力"}}}, {"信息", {2, {"社会"}}},
        {"运动", {2, {"身体"}}}, {"格斗", {2, {"身体"}}}, {"投掷", {2, {"灵巧"}}}, {"生存", {2, {"身体"}}}, {"自我", {2, {"精神"}}},
        {"手工", {2, {"灵巧"}}}, {"幸运", {2, {"运势"}}}};
    return skills;
}

std::string handleEmoklore(Locale loc, const std::string& args, const Message& msg) {
    const std::string text = card_text::halfWidth(trim(args));
    const size_t nameEnd = (std::min)(text.find_first_of("0123456789+-* "), text.size());
    const std::string name = text.substr(0, nameEnd);
    size_t p = (std::min)(text.find_first_not_of("0123456789", nameEnd), text.size());
    const std::string levelText = text.substr(nameEnd, p - nameEnd);
    char op = 0;
    int bonus = 0;
    if (p < text.size() && text[p] != ' ') {
        op = text[p];
        const size_t end = (std::min)(text.find_first_not_of("0123456789", p + 1), text.size());
        bonus = parseIntOr(text.substr(p + 1, end - p - 1), -1);
        if (bonus < 0 || bonus > 100) return i18n_.tr(loc, "help.topic.ek");
        p = end;
    }
    const std::string aim = trim(text.substr(p));
    if ((name.empty() && levelText.empty()) || (name.empty() && aim.empty())) return i18n_.tr(loc, "help.topic.ek");

    const auto recorded = name.empty() ? std::nullopt : aiGetAttr(msg, name);
    const int level = !levelText.empty() ? parseIntOr(levelText, 0) : recorded.value_or(0);
    std::optional<int> target;
    if (!aim.empty()) target = sumOfAttributes(msg, aim);
    else if (const auto skill = emokloreSkills().find(name); skill != emokloreSkills().end()) {
        int best = 0;
        for (const auto& ability : skill->second.abilities) best = (std::max)(best, aiGetAttr(msg, ability).value_or(0));
        target = skill->second.kind == 0 ? level + best : skill->second.kind == 1 ? (best + 1) / 2 : best;
    } else target = level;
    if (!target) return i18n_.tr(loc, "dice.check.no_card", {{"attr", aim}});

    int count = (std::max)(level, 1);
    count = op == '*' ? count * bonus : op == '-' ? count - bonus : count + bonus;
    count = (std::clamp)(count, 1, 200);
    int successes = 0;
    std::vector<int> values;
    std::string dice;
    for (int i = 0; i < count; ++i) {
        const int value = die(10);
        values.push_back(value);
        successes += (value <= *target) + (value == 1) - (value == 10);
        dice += (i ? "," : "") + std::to_string(value);
    }
    recordDiceSamples(msg, 10, values);
    const char* grade = successes < 0 ? "fumble" : successes == 0 ? "failure" : successes == 1 ? "single" : successes == 2 ? "double"
        : successes == 3 ? "triple" : successes < 10 ? "miracle" : "catastrophe";
    return i18n_.tr(loc, "fun.ek.result", {{"nick", displayName(msg)}, {"skill", name.empty() ? std::string() : "「" + trim(text.substr(0, p)) + "」"}, {"dice", dice}, {"count", std::to_string(count)},
        {"target", std::to_string(*target)}, {"successes", std::to_string(successes)}, {"grade", i18n_.tr(loc, std::string("fun.ek.") + grade)}});
}

std::string handleEmokloreCards(Locale loc, const std::string& args, const Message& msg) {
    const int count = (std::clamp)(parseIntOr(args, 1), 1, 10);
    static const char* const abilities[] = {"身体", "灵巧", "精神", "五感", "知力", "魅力", "社会"};
    std::string out;
    for (int i = 0; i < count; ++i) {
        std::array<int, 7> values;
        values.fill(1);
        for (int points = 25 - 7; points > 0;) if (int& value = values[static_cast<size_t>(die(7) - 1)]; value < 6) { ++value; --points; }
        out += "\n";
        for (size_t k = 0; k < values.size(); ++k) out += std::string(abilities[k]) + ":" + std::to_string(values[k]) + " ";
        out += "运势:" + std::to_string(die(6)) + " HP:" + std::to_string(values[0] + 10) + " MP:" + std::to_string(values[2] + values[4]);
    }
    return i18n_.tr(loc, "fun.ek.build", {{"nick", displayName(msg)}, {"res", out}});
}

/// `.find 词…`：在帮助词条的标题与正文里查找，全部词都出现才算命中。
std::string handleFind(Locale loc, const std::string& args, const Message& msg) {
    if (trim(args).empty()) return i18n_.tr(loc, "help.topic.find");
    return searchHelpText(loc, args, msg).value_or(i18n_.tr(loc, "help.unknown", {{"topic", args}}));
}

/// 在帮助条目的标题与正文里查找，没有命中时为空。只命中一条时直接显示该条目；
/// @p redirected 表示由 `.help` 转来，此时先说明显示的是哪一条。
std::optional<std::string> searchHelpText(Locale loc, const std::string& args, const Message& msg, bool redirected = false) {
    std::vector<std::string> words;
    int page = 1;
    std::istringstream input(toLower(args));
    for (std::string word; input >> word;) {
        if (word.starts_with("--page=")) page = (std::max)(1, parseIntOr(word.substr(7), 1));
        else words.push_back(word);
    }
    if (words.empty()) return std::nullopt;
    struct Hit { int score; std::string key, excerpt; };
    std::vector<Hit> hits;
    visitHelp(loc, getGroupSetting(msg, "helpScope"), [&](const HelpEntryView& entry) {
        const auto key = toLower(entry.key), content = toLower(entry.content);
        int score = 0;
        size_t first = std::string::npos;
        for (const auto& word : words) {
            const size_t inText = content.find(word);
            if (key.find(word) != std::string::npos) score += key == word ? 1000 : 100;
            else if (inText == std::string::npos) return true;
            for (size_t at = inText, n = 0; at != std::string::npos && n < 20; at = content.find(word, at + word.size()), ++n) ++score;
            if (first == std::string::npos) first = inText;
        }
        // 命中处前后的一小段文字。
        const std::string& text = entry.content;
        size_t from = first == std::string::npos || first < 24 ? 0 : first - 24, to = (std::min)(text.size(), from + 96);
        while (from > 0 && (static_cast<unsigned char>(text[from]) & 0xC0) == 0x80) --from;
        while (to < text.size() && (static_cast<unsigned char>(text[to]) & 0xC0) == 0x80) ++to;
        std::string excerpt = text.substr(from, to - from);
        for (char& c : excerpt) if (c == '\n' || c == '\r' || c == '\t') c = ' ';
        hits.push_back({score, entry.key, (from ? "…" : "") + trim(excerpt) + (to < text.size() ? "…" : "")});
        return true;
    });
    if (hits.empty()) return std::nullopt;
    std::string topic;
    for (const auto& word : words) topic += (topic.empty() ? "" : " ") + word;
    std::stable_sort(hits.begin(), hits.end(), [](const Hit& a, const Hit& b) { return a.score > b.score; });
    if (hits.size() == 1) if (auto entry = selectHelpExact(toLower(hits.front().key), msg, loc))
        return (redirected ? i18n_.tr(loc, "help.redirect", {{"topic", topic}, {"match", hits.front().key}}) + "\n" : std::string())
            + renderSelectedHelp(*entry, msg, loc);
    constexpr size_t pageSize = 8;
    const size_t pages = (hits.size() + pageSize - 1) / pageSize, current = (std::min)(static_cast<size_t>(page), pages);
    const auto prefixes = commandPrefixes();
    std::string list;
    for (size_t i = (current - 1) * pageSize; i < hits.size() && i < current * pageSize; ++i)
        list += "\n" + (prefixes.empty() ? "." : prefixes.front()) + "help " + hits[i].key + "\n  " + hits[i].excerpt;
    auto reply = i18n_.tr(loc, "help.found", {{"count", std::to_string(hits.size())}, {"list", list}, {"page", std::to_string(current)}, {"pages", std::to_string(pages)}});
    if (current < pages) reply += "\n" + i18n_.tr(loc, "help.found_more", {{"topic", topic}, {"next", std::to_string(current + 1)}});
    return reply;
}

std::optional<std::string> tryHandleTableDice(Locale loc, const Message& msg, const std::string& cmd) {
    const auto [word, args] = splitCommand(cmd);
    const auto name = toLower(word);
    if (name == "find") return handleFind(loc, args, msg);
    static const std::set<std::string> names = {"jsr", "drl", "drlh", "who", "rsr", "ek", "ekgen"};
    if (!names.count(name)) return std::nullopt;
    if (!groupFeatureEnabled(msg, "roll")) return std::string();
    if (name == "jsr") return handleDistinctRoll(loc, args, msg);
    if (name == "drl" || name == "drlh") return handleLots(loc, args, msg, name == "drlh");
    if (name == "who") return handleWho(loc, args, msg);
    if (name == "rsr") return handleShadowrun(loc, args, msg);
    if (name == "ek") return handleEmoklore(loc, args, msg);
    return handleEmokloreCards(loc, args, msg);
}
