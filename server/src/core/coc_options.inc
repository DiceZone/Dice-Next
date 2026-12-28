// Included inside CommandRouter: 待成长技能、神话淬炼（可选规则）与对抗检定规则。

/// 使用后能获得成长标记的技能。属性、幸运、理智、信用评级与克苏鲁神话不会。
bool growsByUse(const Message& msg, const std::string& skill) const {
    static const std::set<std::string> fixed = {"力量", "体质", "体型", "敏捷", "外貌", "智力", "意志", "教育", "幸运", "理智",
        "生命值", "魔法值", "移动力", "体格", "灵感", "知识", "信用评级", "克苏鲁神话"};
    const auto key = CharacterCardStore::canonical(skill);
    return !key.empty() && !fixed.count(key)
        && (cards_.getAttr(msg.senderId, cardScope(msg), key) || defaultAttr(key) || derivedAttr(msg, key));
}
json growthMarks(const Message& msg) const {
    try { auto saved = json::parse(getUserSetting(msg, "growth")); if (saved.is_object()) return saved; } catch (...) {}
    return json::object();
}
std::vector<std::string> growthList(const Message& msg) const {
    const auto marks = growthMarks(msg);
    const auto card = cards_.boundCard(msg.senderId, cardScope(msg));
    return marks.contains(card) && marks[card].is_array() ? marks[card].get<std::vector<std::string>>() : std::vector<std::string>{};
}
void saveGrowthList(const Message& msg, const std::vector<std::string>& skills) {
    auto marks = growthMarks(msg);
    const auto card = cards_.boundCard(msg.senderId, cardScope(msg));
    if (skills.empty()) marks.erase(card); else marks[card] = skills;
    setUserSetting(msg, "growth", marks.dump());
}
/// 检定成功：记下这项技能，供 `.en` 统一成长。
void markGrowth(const Message& msg, const std::string& label) {
    const auto skill = trim(label.substr(0, label.find_first_of("+-*/(")));
    if (msg.senderId.empty() || (msg.extra.is_object() && msg.extra.contains("__card")) || !growsByUse(msg, skill)) return;
    auto skills = growthList(msg);
    const auto key = CharacterCardStore::canonical(skill);
    if (skills.size() >= 100 || std::find(skills.begin(), skills.end(), key) != skills.end()) return;
    skills.push_back(key);
    saveGrowthList(msg, skills);
}
void unmarkGrowth(const Message& msg, const std::string& skill) {
    auto skills = growthList(msg);
    if (std::erase(skills, CharacterCardStore::canonical(skill))) saveGrowthList(msg, skills);
}
static std::string joinNames(const std::vector<std::string>& names) {
    std::string out;
    for (const auto& name : names) out += (out.empty() ? "" : "、") + name;
    return out;
}

/// 神话淬炼：克苏鲁神话高于理智后，理智损失减半（向上取整），此后不再失去这个状态。
bool mythosHardeningOn(const Message& msg) const { return getGroupSetting(msg, "mythosHardening") == "1"; }
static bool cardHardened(const json& data) {
    const auto meta = data.find("__meta");
    return meta != data.end() && meta->is_object() && meta->value("mythosHardened", false);
}
bool mythosHardened(const Message& msg, const json& data) const {
    if (cardHardened(data)) return true;
    const auto mythos = cards_.getAttr(msg.senderId, cardScope(msg), "克苏鲁神话");
    const auto san = cards_.getAttr(msg.senderId, cardScope(msg), "理智");
    return mythos && san && *mythos > *san;
}
std::optional<std::string> tryHandleMh(Locale loc, const Message& msg, const std::string& cmd) {
    auto [word, args] = splitCommand(cmd);
    if (toLower(word) != "mh") return std::nullopt;
    const auto sub = toLower(trim(args));
    if (sub == "on" || sub == "off") {
        if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
        setGroupSetting(msg, "mythosHardening", sub == "on" ? "1" : "0");
        return i18n_.tr(loc, sub == "on" ? "card.mh.on" : "card.mh.off");
    }
    const auto card = cards_.snapshot(msg.senderId, cards_.boundCard(msg.senderId, cardScope(msg)));
    if (sub == "add" || sub == "del") {
        if (!card) return coc7SanityText(loc, "no_san");
        if (cards_.cardLocked(msg.senderId, cardScope(msg), "w")) return i18n_.tr(loc, "card.locked_w");
        auto data = card->data;
        if (!data.contains("__meta") || !data["__meta"].is_object()) data["__meta"] = json::object();
        data["__meta"]["mythosHardened"] = sub == "add";
        if (!cards_.replaceSnapshot(msg.senderId, *card, data)) return coc7SanityText(loc, "conflict");
        return i18n_.tr(loc, sub == "add" ? "card.mh.added" : "card.mh.removed", {{"nick", displayName(msg)}});
    }
    if (!sub.empty() && sub != "show") return i18n_.tr(loc, "help.topic.mh");
    return i18n_.tr(loc, mythosHardeningOn(msg) ? "card.mh.state_on" : "card.mh.state_off") + "\n"
        + i18n_.tr(loc, card && mythosHardened(msg, card->data) ? "card.mh.hardened" : "card.mh.normal", {{"nick", displayName(msg)}});
}

/// 对抗检定同等级时的规则：1 比较技能值（规则书），2 比较出目。
int opposedRule(const Message& msg) const { return getGroupSetting(msg, "ravRule") == "1" ? 1 : 2; }
std::optional<std::string> tryHandleSetrav(Locale loc, const Message& msg, const std::string& cmd) {
    if (!toLower(cmd).starts_with("setrav")) return std::nullopt;
    const auto rest = toLower(trim(cmd.substr(6)));
    if (rest.empty() || rest == "show") return i18n_.tr(loc, "setcoc.rav_show", {{"rule", i18n_.tr(loc, "setcoc.rav_rule" + std::to_string(opposedRule(msg)))}});
    if (rest != "1" && rest != "2" && rest != "clr") return i18n_.tr(loc, "help.topic.setrav");
    if (!senderIsGroupAdmin(msg)) return i18n_.tr(loc, "gate.no_perm");
    setGroupSetting(msg, "ravRule", rest == "1" ? "1" : "2");
    return i18n_.tr(loc, "setcoc.rav_set", {{"rule", i18n_.tr(loc, "setcoc.rav_rule" + std::to_string(opposedRule(msg)))}});
}

/// `(5,30)`、`(5)`、`(,30)`：双方指定的出目，0 表示照常掷骰。不是这种写法时返回空。
static std::optional<std::pair<int, int>> takeOpposedRolls(std::string& text) {
    static const std::regex shape("^\\(\\s*(\\d{0,3})\\s*(?:(?:,|，)\\s*(\\d{0,3})\\s*)?\\)\\s*");
    std::smatch m;
    if (!std::regex_search(text, m, shape) || (m[1].length() == 0 && m[2].length() == 0)) return std::nullopt;
    const auto rest = m.suffix().str();
    if (!rest.empty() && arith::isOperator(rest[0])) return std::nullopt;   // (60)/2 是算式
    std::pair<int, int> rolls{parseIntOr(m[1].str(), 0), parseIntOr(m[2].str(), 0)};
    text = rest;
    return rolls;
}
/// 「斗殴 70 闪避 40」「斗殴 闪避 40」：技能名后面单独写的数值归到该技能。
static std::vector<std::string> opposedSides(const std::vector<std::string>& words, bool versus) {
    std::vector<std::string> sides;
    for (const auto& word : words) {
        const bool value = isAllDigits(word) && !sides.empty() && (words.size() > 2)
            && sides.back().find_first_of("0123456789") == std::string::npos;
        if (value) sides.back() += word; else sides.push_back(word);
    }
    if (versus && sides.size() == 1) sides.push_back(sides.front().substr(0, sides.front().find_first_of("0123456789")));
    if (sides.size() == 2 && sides[1].empty()) sides.pop_back();
    return sides;
}
