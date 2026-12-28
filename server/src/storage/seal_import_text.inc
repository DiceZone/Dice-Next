// Included by seal_import.h: configs/text-template.yaml → 回复文案。
//
// 海豹把一句回复拆成几段互相引用的模板，DiceNext 则是一条文案配若干变量，所以每个目标都从
// 海豹的顶层模板展开；展开后仍有 DiceNext 没有的变量时不启用，原文放进「旧版文案」供查看。

struct TextTarget {
    const char* key;        // DiceNext 文案键
    const char* source;     // 海豹「分组:键」
    std::vector<std::pair<const char*, const char*>> variables;   // 海豹变量 → DiceNext 写法
    std::vector<std::pair<const char*, const char*>> phrases{};   // 展开前先替换的整段写法
    const char* suffix = "";
    bool reason = false;    // 带掷骰原因的那一条
};

inline const std::vector<TextTarget>& textTargets() {
    using Pairs = std::vector<std::pair<const char*, const char*>>;
    static const Pairs roll{{"$t结果文本", "{res}"}, {"$t次数", "{turn}"}};
    static const Pairs check{{"$t属性表达式文本", "{attr}"}, {"$t结果文本", "{@COC:检定_单项结果文本}"}, {"$t检定表达式文本", "D100"},
        {"$t骰子出目", "{result}"}, {"$t判定值", "{rate}"}, {"$t检定计算过程", ""}, {"$t判定结果", "{level}"}, {"$t附加判定结果", ""}};
    static const Pairs rolled{{"{$t检定表达式文本}={$t骰子出目}", "{roll}"}};   // {roll} 已含算式与奖惩骰过程
    static const Pairs growth{{"$t技能", "{attr}"}, {"$t新值", "{final}"}, {"$t增量", "{change}"}};
    static const Pairs growthPhrases{{"D100={$t骰子出目}/{$t判定值}", "{res}"}, {"{$t表达式文本}={$t增量}", "{change}"}, {"\n{COC:属性设置_保存提醒}", ""}};
    static const std::vector<TextTarget> targets = [] {
        std::vector<TextTarget> out{
        {"dice.level.critical", "COC:判定_大成功", {}}, {"dice.level.extreme", "COC:判定_成功_极难", {}}, {"dice.level.hard", "COC:判定_成功_困难", {}},
        {"dice.level.regular", "COC:判定_成功_普通", {}}, {"dice.level.failure", "COC:判定_失败", {}}, {"dice.level.fumble", "COC:判定_大失败", {}},
        {"dice.roll.result", "核心:骰点", roll}, {"dice.roll.result_reason", "核心:骰点", roll, {}, "", true},
        {"dice.roll.multi", "核心:骰点_多轮", roll}, {"dice.roll.multi_reason", "核心:骰点_多轮", roll, {}, "", true},
        {"dice.roll.too_many", "核心:骰点_轮数过多警告", {}}, {"dice.roll.hidden", "核心:暗骰_群内", {}},
        {"dice.check.result", "COC:检定", check, rolled}, {"dice.check.result_reason", "COC:检定", check, rolled, "", true},
        {"dice.check.hidden", "COC:检定_暗中_群内", {{"$t属性表达式文本", "{attr}"}}},
        {"dice.coc.build", "COC:制卡", {{"$t制卡结果文本", "{res}"}}}, {"dice.dnd.build", "DND:制卡_自由分配模式", {{"$t制卡结果文本", "{res}"}}},
        {"card.show", "COC:属性设置_列出", {{"$t属性信息", "{detail}"}}},
        {"card.empty", "COC:属性设置_列出_未发现记录", {}}, {"card.cleared", "COC:属性设置_清除", {}, {{"，共计{$t数量}条", ""}}},
        {"card.st.done", "COC:属性设置", {{"$t有效数量", "{cnt}"}, {"$t规则模板", ""}}},
        {"card.sc.result", "COC:理智检定", {{"$t结果文本", "{@COC:理智检定_单项结果文本}"}, {"$t检定表达式文本", "D100"}, {"$t骰子出目", "{res}"}, {"$t判定值", "{san}"},
            {"$t检定计算过程", ""}, {"$t判定结果", "{grade}"}, {"$t旧值", "{san}"}, {"$t新值", "{final}"}, {"$t附加语", ""}, {"$t提示_角色疯狂", ""}},
            {rolled[0], {"{$t表达式文本}={$t表达式原始值}{ $t表达式原始值 != $t表达式调整值 ? `➯{$t表达式调整值}` : '' }", "{loss}"},
             {"{$t表达式文本}={$t表达式值}", "{loss}"}, {"\n{$t提示_角色疯狂}", ""}}},
        {"card.insane.temp", "COC:疯狂发作_即时症状", {}, {{"{$t表达式文本}\n{$t疯狂描述}", "{res}"}}},
        {"card.insane.long", "COC:疯狂发作_总结症状", {}, {{"{$t表达式文本}\n{$t疯狂描述}", "{res}"}}},
        {"card.en.success", "COC:技能成长", growth, growthPhrases}, {"card.en.fail", "COC:技能成长", growth, growthPhrases},
        {"card.en.fail_grow", "COC:技能成长", growth, growthPhrases},
        {"setcoc.show", "COC:设置房规_当前", {{"$t房规", "{rule}"}}, {{"\n{$t房规文本}", ""}}},
        {"dnd.rc.result", "DND:检定", {{"$t技能", "{attr}"}, {"$t检定过程文本", "{roll} {mod}"}, {"$t检定结果", "{total}"}}},
        {"dnd.ds.critfail", "DND:死亡豁免_D1_附加语", {}}, {"dnd.ds.miracle", "DND:死亡豁免_D20_附加语", {}},
        {"dnd.ds.fail", "DND:死亡豁免_失败_附加语", {}}, {"dnd.ds.success", "DND:死亡豁免_成功_附加语", {}},
        {"dnd.ds.stabilized", "DND:死亡豁免_结局_伤势稳定", {}}, {"dnd.ds.dead", "DND:死亡豁免_结局_角色死亡", {}},
        {"buff.cleared", "DND:BUFF设置_清除", {}, {{"，共计{$t数量}条", ""}}},
        {"init.cleared", "DND:先攻_清除列表", {}}, {"init.list", "DND:先攻_查看_前缀", {}, {}, "{list}"},
        {"event.poke", "其它:戳一戳", {}}, {"deck.empty", "其它:抽牌_列表_没有牌组", {}}, {"deck.no_deck", "其它:抽牌_找不到牌组", {}},
        {"deck.result", "其它:抽牌_结果前缀", {}, {}, "{res}"},
        {"fun.name.result", "其它:随机名字", {{"$t随机名字文本", "{res}"}}},
        {"fun.jrrp", "娱乐:今日人品", {{"$t人品", "{res}"}}},
        {"ob.joined", "日志:OB_开启", {}}, {"ob.exit", "日志:OB_关闭", {}}, {"sn.auto_off", "日志:名片_取消设置", {}},
        {"sn.auto_on", "日志:名片_自动设置", {{"$t名片预览", "{card}"}, {"$t名片格式", "{card}"}}},
        {"log.uploaded", "日志:记录_上传_成功", {{"$t日志链接", "{url}"}}}, {"log.upload_failed", "日志:记录_上传_失败", {{"$t错误原因", "{error}"}}},
        {"log.off", "日志:记录_关闭_成功", {{"$t记录名称", "{log_name}"}, {"$t当前记录条数", "{count}"}}}, {"log.not_recording", "日志:记录_关闭_失败", {}},
        {"log.resumed", "日志:记录_开启_成功", {{"$t记录名称", "{log_name}"}, {"$t当前记录条数", "{count}"}}},
        {"log.need_new", "日志:记录_开启_失败_尚未新建", {}}, {"log.not_found", "日志:记录_开启_失败_无此记录", {{"$t记录名称", "{name}"}}},
        {"log.already_on", "日志:记录_开启_失败_未结束的记录", {{"$t记录名称", "{log_name}"}}},
        {"log.new", "日志:记录_新建", {{"$t记录名称", "{log_name}"}}}, {"log.exists", "日志:记录_新建_失败_未结束的记录", {{"$t记录名称", "{log_name}"}}},
        {"log.ended", "日志:记录_结束", {{"$t记录名称", "{log_name}"}, {"$t当前记录条数", "{count}"}}},
        {"log.deleted", "日志:记录_删除_成功", {{"$t记录名称", "{name}"}}},
        {"bot.on", "核心:骰子开启", {{"常量:APPNAME", "Dice!Next"}}, {{" {常量:VERSION}", ""}, {"{常量:VERSION}", ""}}}, {"bot.off", "核心:骰子关闭", {}},
        {"event.group_joined", "核心:骰子进群", {}}, {"event.friend_welcome", "核心:骰子成为好友", {}},
        {"dismiss.leaving", "核心:骰子退群预告", {}}, {"event.leave_unused", "核心:骰子自动退群告别语", {}},
        {"help.topic.骰主", "核心:骰子帮助文本_骰主", {}}, {"help.topic.协议", "核心:骰子帮助文本_协议", {}},
        {"fun.nn.set", "核心:昵称_改名", {{"$t旧昵称", "{old}"}, {"$t玩家", "{new}"}}, {{"({$t帐号ID})", ""}}},
        {"pc.new", "核心:角色管理_新建", {{"$t角色名", "{name}"}}}, {"pc.new_exists", "核心:角色管理_新建_已存在", {{"$t角色名", "{name}"}}},
        {"pc.bound", "核心:角色管理_绑定_成功", {{"$t角色名", "{name}"}}}, {"pc.unbound", "核心:角色管理_绑定_解除", {{"$t角色名", "{name}"}}},
        {"pc.not_found", "核心:角色管理_绑定_失败", {{"$t角色名", "{name}"}}}, {"pc.deleted", "核心:角色管理_删除成功", {{"$t角色名", "{name}"}}},
        {"pc.no_bound", "核心:角色管理_绑定_并未绑定", {}},
        {"fun.set.done", "核心:设定默认骰子面数", {{"$t个人骰子面数", "{default}"}}}, {"fun.set.reset", "核心:设定默认骰子面数_重置", {}},
        {"send.done", "核心:留言_已记录", {}}, {"gate.no_perm", "核心:提示_无权限", {}}, {"censor.danger", "核心:拦截_完全拦截_收到的指令", {}},
        {"shortcut.list", "核心:快捷指令_列表", {{"$t列表内容", "{list}"}}}, {"shortcut.list_empty", "核心:快捷指令_列表_空", {}}};
        const Pairs alias{{"$t指令来源", "{source}"}, {"$t快捷指令名", "{shortcut}"}, {"$t指令", "{command}"}, {"$t目标指令", "{command}"}};
        for (const auto& [key, source] : std::vector<std::pair<const char*, const char*>>{
                {"shortcut.list_item", "核心:快捷指令_列表_单行"}, {"shortcut.added", "核心:快捷指令_新增"}, {"shortcut.replaced", "核心:快捷指令_替换"},
                {"shortcut.removed", "核心:快捷指令_删除"}, {"shortcut.trigger_prefix", "核心:快捷指令触发_前缀"}})
            out.push_back({key, source, alias});
        return out;
    }();
    return targets;
}

struct TextVariant { std::string text; int weight = 1; };
using TextLibrary = std::map<std::string, std::vector<TextVariant>>;

inline TextLibrary readTexts(const fs::path& dice, std::set<std::string>& edited) {
    TextLibrary library;
    const auto file = dice / "configs" / "text-template.yaml";
    if (!fs::exists(file)) return library;
    if (!res::safePath(dice, file)) throw std::runtime_error("text-template.yaml 是链接或超出所选目录");
    const auto root = YAML::Load(readFile(file));
    if (!root.IsMap()) throw std::runtime_error("text-template.yaml 的内容不是键值对");
    for (const auto& group : root) {
        if (!group.first.IsScalar() || !group.second.IsMap()) continue;
        for (const auto& item : group.second) {
            if (!item.first.IsScalar() || !item.second.IsSequence()) continue;
            const auto key = group.first.Scalar() + ":" + item.first.Scalar();
            auto& variants = library[key];
            for (const auto& entry : item.second) {
                if (!entry.IsSequence() || entry.size() == 0 || !entry[0].IsScalar()) continue;
                TextVariant variant{entry[0].Scalar(), 1};
                if (entry.size() > 1 && entry[1].IsScalar()) try { variant.weight = std::stoi(entry[1].Scalar()); } catch (...) {}
                const auto hash = std::stoull(res::hash(key + "\n" + variant.text), nullptr, 16);
                if (!std::binary_search(defaultTextHashes.begin(), defaultTextHashes.end(), hash)) edited.insert(key);
                if (variant.weight > 0) variants.push_back(std::move(variant));
            }
        }
    }
    return library;
}

inline void replaceAll(std::string& text, const std::string& from, const std::string& to) {
    for (size_t at = 0; !from.empty() && (at = text.find(from, at)) != std::string::npos; at += to.size()) text.replace(at, from.size(), to);
}

/// 「{% $t人品 > 95 ? 'A', $t人品 > 80 ? 'B', 1 ? 'C' %}」→「{grade:res?96=A&81=B&else=C}」。
inline std::optional<std::string> gradedText(const std::string& body, const std::string& variable, const std::string& field) {
    static const std::regex branch(R"re(^\s*(?:(\$t[^\s<>=?]+)\s*(>=|>)\s*(\d{1,6})|(1|true))\s*\?\s*(?:'((?:[^'\\]|\\.)*)'|"((?:[^"\\]|\\.)*)"|`([^`{]*)`)\s*(,|$))re");
    std::string rest = body, out;
    std::smatch match;
    while (!trim(rest).empty()) {
        if (!std::regex_search(rest, match, branch)) return std::nullopt;
        const auto text = match[5].matched ? match[5].str() : match[6].matched ? match[6].str() : match[7].str();
        if (text.find_first_of("&{}") != std::string::npos) return std::nullopt;
        std::string key = "else";
        if (match[1].matched) {
            if (match[1].str() != variable) return std::nullopt;
            key = std::to_string(std::stol(match[3].str()) + (match[2].str() == ">" ? 1 : 0));
        }
        out += (out.empty() ? "" : "&") + key + "=" + text;
        rest = match.suffix().str();
    }
    return out.empty() ? std::nullopt : std::optional<std::string>("{grade:" + field + "?" + out + "}");
}

class TextConverter {
public:
    TextConverter(const TextLibrary& library, const TextTarget& target) : library_(library), target_(target) {
        for (const auto& [from, to] : target.variables) variables_[from] = to;
        variables_.try_emplace("$t玩家", "{nick}"); variables_.try_emplace("$t玩家_RAW", "{nick}");
        variables_.try_emplace("核心:骰子名字", "{self}");
        variables_.try_emplace("$t原因", target.reason ? "{reason}" : "");
    }
    std::vector<TextVariant> convert() {
        auto out = expandKey(target_.source, 0);
        for (auto& variant : out) variant.text += target_.suffix;
        return out;
    }
    std::set<std::string> used, unknown;
private:
    std::vector<TextVariant> expandKey(const std::string& key, int depth) {
        used.insert(key);
        const auto found = library_.find(key);
        if (found == library_.end() || depth > 4) { unknown.insert(key); return {}; }
        std::vector<TextVariant> out;
        for (const auto& variant : found->second)
            for (auto& text : expand(variant.text, depth)) if (out.size() < 64) out.push_back({std::move(text.text), text.weight * variant.weight});
        return out;
    }
    static void append(std::vector<TextVariant>& all, const std::vector<TextVariant>& parts) {
        std::vector<TextVariant> next;
        for (const auto& head : all) for (const auto& part : parts)
            if (next.size() < 64) next.push_back({head.text + part.text, (std::min)(999999, head.weight * part.weight)});
        all = std::move(next);
    }
    std::vector<TextVariant> value(const std::string& replacement, int depth) {
        if (replacement.rfind("{@", 0) == 0) return expandKey(replacement.substr(2, replacement.size() - 3), depth + 1);
        return {{replacement, 1}};
    }
    std::vector<TextVariant> expand(std::string text, int depth) {
        replaceAll(text, "\\n", "\n"); replaceAll(text, "\\t", "\t");
        for (const auto& [from, to] : target_.phrases) replaceAll(text, from, to);
        std::vector<TextVariant> all{{"", 1}};
        for (size_t i = 0; i < text.size();) {
            if (text[i] != '{') {
                const auto next = (std::min)(text.find('{', i), text.size());
                append(all, {{text.substr(i, next - i), 1}}); i = next; continue;
            }
            const bool block = text.compare(i, 2, "{%") == 0;
            size_t end = std::string::npos;
            if (block) end = text.find("%}", i + 2);
            else for (size_t at = i + 1, level = 1; at < text.size(); ++at) {
                if (text[at] == '{') ++level;
                else if (text[at] == '}' && --level == 0) { end = at; break; }
            }
            if (end == std::string::npos) { unknown.insert(text.substr(i, 40)); return {}; }
            const auto inner = trim(text.substr(i + (block ? 2 : 1), end - i - (block ? 2 : 1)));
            i = end + (block ? 2 : 1);
            if (inner.empty() || (!block && dicenextPlaceholder(inner))) { append(all, {{inner.empty() ? "" : "{" + inner + "}", 1}}); continue; }
            if (const auto it = variables_.find(inner); it != variables_.end()) { append(all, value(it->second, depth)); continue; }
            if (inner == "$t原因句子") {   // 「由于…，」只出现在带原因的那条里
                if (target_.reason) append(all, expandKey("核心:骰点_原因", depth + 1));
                else used.insert("核心:骰点_原因");
                continue;
            }
            static const std::regex reason(R"re(^\$t原因\s*\?\s*'([^'{}]*)'\s*\+\s*\$t原因\s*\+\s*'([^'{}]*)'$)re");
            if (std::smatch match; std::regex_match(inner, match, reason)) {
                if (target_.reason) append(all, {{match[1].str() + "{reason}" + match[2].str(), 1}});
                continue;
            }
            if (library_.count(inner)) { append(all, expandKey(inner, depth + 1)); continue; }
            if (inner == "$t判定结果") {
                const std::string key = target_.key;
                if (key.rfind("card.en.", 0) == 0) { append(all, expandKey(key == "card.en.success" ? "COC:判定_成功_普通" : "COC:判定_失败", depth + 1)); continue; }
            }
            if (inner == "$t结果文本" && std::string(target_.key).rfind("card.en.", 0) == 0) {
                const std::string key = target_.key;
                append(all, expandKey(key == "card.en.success" ? "COC:技能成长_结果_成功_无后缀"
                    : key == "card.en.fail" ? "COC:技能成长_结果_失败" : "COC:技能成长_结果_失败变更_无后缀", depth + 1));
                continue;
            }
            bool converted = false;
            for (const auto& [name, to] : variables_) {
                if (to.size() < 3 || to.front() != '{' || to.find('}') != to.size() - 1) continue;
                if (const auto graded = gradedText(inner, name, to.substr(1, to.size() - 2))) { append(all, {{*graded, 1}}); converted = true; break; }
            }
            if (converted) continue;
            unknown.insert(inner.size() > 60 ? legacyv2::utf8Truncate(inner, 57) + "..." : inner);
        }
        if (text.find("#{") != std::string::npos || text.find("###") != std::string::npos) unknown.insert("#{…}");
        return all;
    }
    /// 整段替换时已经写成 DiceNext 变量的部分。
    bool dicenextPlaceholder(const std::string& inner) const {
        for (const auto& [unused, to] : target_.phrases) if (std::string(to).find("{" + inner + "}") != std::string::npos) return true;
        return false;
    }
    const TextLibrary& library_;
    const TextTarget& target_;
    std::map<std::string, std::string> variables_;
};

inline int importTexts(Context& ctx, I18n& i18n, const fs::path& dice, int& orphans, json& details) {
    std::set<std::string> edited;
    const auto library = readTexts(dice, edited);
    auto* st = ctx.db.getStorage();
    if (!st || edited.empty()) return 0;
    int imported = 0;
    std::set<std::string> covered;
    const auto write = [&](const std::string& key, const std::string& value) {
        const auto rows = st->get_all<I18nOverrideRow>(orm::where(orm::c(&I18nOverrideRow::locale) == std::string("zh-Hans")
            and orm::c(&I18nOverrideRow::key) == key));
        if (rows.empty()) { I18nOverrideRow row; row.locale = "zh-Hans"; row.key = key; row.value = value; st->insert(row); }
        else {
            if (rows.front().value != value && !ctx.opts.overwriteData) return false;
            auto row = rows.front(); row.value = value; st->update(row);
        }
        i18n.setOverride(Locale::kZhHans, key, value);
        return true;
    };
    const auto stored = [](const std::vector<TextVariant>& variants) {
        if (variants.size() == 1) return variants.front().text;
        json items = json::array();
        for (const auto& variant : variants) items.push_back({{"text", variant.text}, {"weight", variant.weight}});
        return weighted_templates::encode(items);
    };

    if (edited.count("核心:骰子名字") && !library.at("核心:骰子名字").empty()) {
        covered.insert("核心:骰子名字");
        const auto name = trim(library.at("核心:骰子名字").front().text);
        const auto current = ctx.cfg.get<std::string>("dice/self_name", std::string());
        const bool plain = !name.empty() && name.find('{') == std::string::npos;
        const bool written = plain && (current.empty() || current == name || ctx.opts.overwriteData);
        if (written) { ctx.cfg.set<std::string>("dice/self_name", name); ctx.cfg.save(); ++imported; }
        details.push_back({{"source", "核心:骰子名字"}, {"target", "dice/self_name"}, {"status", written ? "active" : "conflict"},
            {"issues", json::array()}, {"original", name}});
    }
    for (const auto& target : textTargets()) {
        if (!library.count(target.source)) continue;
        TextConverter converter(library, target);
        std::vector<TextVariant> variants;
        try { variants = converter.convert(); } catch (const std::regex_error&) { converter.unknown.insert("表达式过长"); }
        std::vector<std::string> changed;
        std::set_intersection(converter.used.begin(), converter.used.end(), edited.begin(), edited.end(), std::back_inserter(changed));
        if (changed.empty()) continue;
        covered.insert(changed.begin(), changed.end());
        json issues = json::array();
        for (const auto& name : converter.unknown) issues.push_back("unavailable variable: " + name);
        std::string status = "active";
        if (!issues.empty() || variants.empty()) status = "preserved";
        else {
            try { if (!write(target.key, stored(variants))) status = "conflict"; }
            catch (const std::invalid_argument& error) { status = "preserved"; issues.push_back(error.what()); }
        }
        if (status == "active") ++imported;
        else for (const auto& key : changed) { write("legacy.seal." + key, stored(library.at(key))); ++orphans; }
        details.push_back({{"source", target.source}, {"target", target.key}, {"status", status}, {"issues", issues},
            {"original", library.at(target.source).empty() ? "" : library.at(target.source).front().text}});
    }
    for (const auto& key : edited) {
        if (covered.count(key) || library.at(key).empty()) continue;
        std::string value;
        try { value = stored(library.at(key)); } catch (const std::invalid_argument&) { value = library.at(key).front().text; }
        write("legacy.seal." + key, value); ++orphans;
        details.push_back({{"source", key}, {"target", ""}, {"status", "preserved"}, {"issues", {"no audited mapping"}}, {"original", library.at(key).front().text}});
    }
    return imported;
}
