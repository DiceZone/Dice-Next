// Included by seal_import.h: extensions/reply/*.yaml → 自定义回复。
//
// 只看文字、只回一次的条目成为普通规则，可以在回复页继续编辑。含条件表达式、延迟、私聊或
// 群发结果、执行脚本的条目由生成的 JS 插件承担，内容原样保存在插件里。

struct ReplyItem {
    std::string file;
    int index = 0;
    bool enabled = true, simple = true;
    double interval = 0;
    std::vector<ReplyCondition> conditions;
    std::vector<std::string> expressions;
    std::vector<TextVariant> texts;     // simple 时使用
    json source;                        // 插件使用的原始内容
};

inline json yamlJson(const YAML::Node& node) {
    if (node.IsMap()) {
        json out = json::object();
        for (const auto& item : node) if (item.first.IsScalar()) out[item.first.Scalar()] = yamlJson(item.second);
        return out;
    }
    if (node.IsSequence()) {
        json out = json::array();
        for (const auto& item : node) out.push_back(yamlJson(item));
        return out;
    }
    return node.IsScalar() ? json(node.Scalar()) : json();
}
inline std::string regexLiteral(const std::string& text) {
    std::string out;
    for (const char c : text) { if (std::string("\\^$.|?*+()[]{}/").find(c) != std::string::npos) out += '\\'; out += c; }
    return out;
}
/// 海豹的正则在消息中任意位置查找，DiceNext 的规则要求匹配整条消息。
inline std::string wholeRegex(const std::string& pattern) {
    const bool anchored = pattern.size() > 1 && pattern.front() == '^' && pattern.back() == '$' && pattern[pattern.size() - 2] != '\\'
        && pattern.find('|') == std::string::npos;
    return anchored ? pattern : "[\\s\\S]*?(?:" + pattern + ")[\\s\\S]*";
}

/// 返回 false 表示这个条件只能由插件判断。
inline bool convertCondition(const json& raw, ReplyItem& item) {
    const auto type = raw.value("condType", std::string()), value = trim(raw.contains("value") && raw["value"].is_string() ? raw["value"].get<std::string>() : std::string());
    if (type == "textLenLimit") {
        if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos || value.size() > 6) return false;
        item.conditions.push_back({MatchType::kLength, (raw.value("matchOp", std::string()) == "le" ? "<=" : ">=") + value});
        return true;
    }
    if (type == "exprTrue") { item.expressions.push_back(value); return false; }
    if (type != "textMatch" || value.empty()) return false;
    const auto match = raw.value("matchType", std::string());
    static const std::map<std::string, MatchType> direct{{"matchExact", MatchType::kKeyword}, {"matchPrefix", MatchType::kPrefix},
        {"matchSuffix", MatchType::kSuffix}, {"matchContains", MatchType::kSearch}, {"matchNotContains", MatchType::kExclude}, {"matchFuzzy", MatchType::kSimilar}};
    if (const auto it = direct.find(match); it != direct.end()) { item.conditions.push_back({it->second, value}); return true; }
    std::string pattern;
    if (match == "matchMulti") {
        std::istringstream words(value);
        for (std::string word; std::getline(words, word, '|');) if (!word.empty()) pattern += (pattern.empty() ? "" : "|") + regexLiteral(word);
        pattern = "^(?:" + pattern + ")$";
    } else if (match == "matchRegex") {
        if (value.find("(?P<") != std::string::npos || value.find("(?<") != std::string::npos) return false;   // 具名分组只有插件能取
        pattern = wholeRegex(value);
    } else return false;
    if (!ReplyMatcher::validateRegex(pattern)) return false;
    item.conditions.push_back({MatchType::kRegex, pattern});
    return true;
}

/// 多个结果依次发送：每个结果各选一个变体，中间换条。
inline bool convertResults(const json& results, ReplyItem& item) {
    std::vector<TextVariant> all{{"", 1}};
    bool first = true;
    for (const auto& raw : results) {
        double delay = 0;
        try { delay = std::stod(raw.value("delay", std::string("0"))); } catch (...) {}
        if (raw.value("resultType", std::string()) != "replyToSender" || delay > 0) return false;
        std::vector<TextVariant> next;
        for (const auto& variant : raw.value("message", json::array())) {
            if (!variant.is_array() || variant.empty() || !variant[0].is_string()) continue;
            int weight = 1;
            if (variant.size() > 1 && variant[1].is_string()) try { weight = std::stoi(variant[1].get<std::string>()); } catch (...) {}
            if (weight <= 0) continue;
            for (const auto& head : all) next.push_back({head.text + (first ? "" : "\f") + variant[0].get<std::string>(), head.weight * weight});
        }
        if (next.empty() || next.size() > 64) return false;
        all = std::move(next); first = false;
    }
    if (first) return false;
    item.texts = std::move(all);
    return true;
}

/// 两条规则会不会被同一条消息触发；用来保持海豹「先匹配者优先」的次序。
inline bool mayOverlap(const ReplyItem& a, const ReplyItem& b) {
    const ReplyMatcher matcher;
    const auto accepts = [&](const ReplyItem& item, const std::string& text) {
        return std::all_of(item.conditions.begin(), item.conditions.end(), [&](const auto& c) { return matcher.match(text, c.content, c.type); });
    };
    std::vector<std::string> samples;
    bool positive[2] = {false, false}, exact = false;
    const ReplyItem* items[2] = {&a, &b};
    for (int i = 0; i < 2; ++i) for (const auto& condition : items[i]->conditions) {
        if (ReplyMatcher::isRestriction(condition.type)) continue;
        positive[i] = true;
        if (condition.type != MatchType::kRegex) samples.push_back(condition.content);
        exact = exact || condition.type == MatchType::kKeyword;
        if (condition.type == MatchType::kRegex && condition.content.rfind("^(?:", 0) == 0 && condition.content.ends_with(")$")) {
            std::string word;   // matchMulti 的候选词
            for (size_t at = 4; at + 2 <= condition.content.size(); ++at) {
                const char c = condition.content[at];
                if (c == '|' || at + 2 == condition.content.size()) { samples.push_back(word); word.clear(); }
                else word += c == '\\' ? condition.content[++at] : c;
            }
            exact = true;
        }
    }
    if (!positive[0] || !positive[1]) return true;   // 只有表达式或长度条件，任何消息都可能触发
    if (samples.empty()) return true;                // 两条都是正则，无法判断
    return std::any_of(samples.begin(), samples.end(), [&](const auto& text) { return accepts(a, text) && accepts(b, text); });
}

inline std::vector<ReplyItem> readReplies(const fs::path& root, const fs::path& directory, Notes& notes) {
    std::vector<ReplyItem> items;
    if (!fs::is_directory(directory)) return items;
    std::vector<fs::path> files;
    res::walk(root, directory, [&](const fs::path& path) {
        const auto extension = res::lowerExtension(path);
        const auto name = res::utf8(path.filename()), relative = lower("/" + res::utf8(path.lexically_relative(directory)));
        if ((extension != ".yaml" && extension != ".yml") || name.rfind(".reply", 0) == 0 || name == "info.yaml"
            || relative.find("/assets/") != std::string::npos || relative.find("/images/") != std::string::npos) return;
        files.push_back(path);
    }, [&](const auto& path, const auto& reason) { notes.add(reason, res::utf8(path.filename()), "failed"); });
    const auto main = directory / "reply.yaml";
    std::sort(files.begin(), files.end(), [&](const auto& a, const auto& b) { return std::make_pair(a != main, a) < std::make_pair(b != main, b); });
    for (const auto& file : files) {
        const auto name = res::utf8(file.lexically_relative(directory));
        json config;
        try { config = yamlJson(YAML::Load(readFile(file))); }
        catch (const std::exception& error) { notes.add(std::string("自定义回复文件格式错误：") + error.what(), name, "failed"); continue; }
        if (!config.is_object() || !config.contains("items") || !config["items"].is_array()) continue;
        const auto on = [](const json& value) { return value.value("enable", std::string("true")) != "false"; };
        double interval = 0;
        try { interval = std::stod(config.value("interval", std::string("0"))); } catch (...) {}
        const auto common = config.contains("conditions") && config["conditions"].is_array() ? config["conditions"] : json::array();
        int index = 0;
        for (const auto& raw : config["items"]) {
            ++index;
            if (!raw.is_object() || !raw.contains("conditions") || !raw["conditions"].is_array() || raw["conditions"].empty()
                || !raw.contains("results") || !raw["results"].is_array() || raw["results"].empty()) continue;
            ReplyItem item;
            item.file = name; item.index = index; item.enabled = on(config) && on(raw); item.interval = interval;
            auto conditions = common;
            for (const auto& condition : raw["conditions"]) conditions.push_back(condition);
            for (const auto& condition : conditions) if (!condition.is_object() || !convertCondition(condition, item)) item.simple = false;
            if (!convertResults(raw["results"], item)) item.simple = false;
            item.source = {{"file", name}, {"interval", interval}, {"conditions", conditions}, {"results", raw["results"]}};
            items.push_back(std::move(item));
        }
    }
    return items;
}

inline const char* replyPluginBody() {
    return R"js(
let ext = seal.ext.find('seal-custom-reply');
if (!ext) {
  ext = seal.ext.new('seal-custom-reply', 'SealDice', '1.0.0');
  seal.ext.register(ext);
}
const lastReply = {};
const same = (a, b) => a.toLowerCase() === b.toLowerCase();
const similar = (a, b) => {
  const x = [...a.toLowerCase()], y = [...b.toLowerCase()];
  if (!x.length || !y.length) return false;
  const row = new Array(y.length + 1).fill(0);
  for (const c of x) {
    let diagonal = 0;
    for (let i = 1; i <= y.length; i++) {
      const above = row[i];
      row[i] = c === y[i - 1] ? diagonal + 1 : Math.max(row[i], row[i - 1]);
      diagonal = above;
    }
  }
  return 2 * row[y.length] / (x.length + y.length) >= 0.7;
};
const compile = (source) => {
  let flags = '';
  const text = source.replace(/^\(\?([ims]+)\)/, (all, names) => { flags = names; return ''; }).replace(/\(\?P</g, '(?<');
  try { return new RegExp(text, flags); } catch (error) { console.error('海豹自定义回复的正则无效：' + source); return null; }
};
const accepts = (ctx, text, condition) => {
  const value = String(condition.value === undefined ? '' : condition.value).trim();
  if (condition.condType === 'textLenLimit') {
    const length = [...text].length;
    return condition.matchOp === 'le' ? length <= Number(value) : length >= Number(value);
  }
  if (condition.condType === 'exprTrue') return seal.format(ctx, '{(' + value + ') ? 1 : 0}').trim() === '1';
  let ok = false;
  switch (condition.matchType) {
    case 'matchExact': ok = same(text, value); break;
    case 'matchMulti': ok = value.split('|').includes(text); break;
    case 'matchPrefix': ok = text.toLowerCase().startsWith(value.toLowerCase()); break;
    case 'matchSuffix': ok = text.toLowerCase().endsWith(value.toLowerCase()); break;
    case 'matchContains': return text.toLowerCase().includes(value.toLowerCase());
    case 'matchNotContains': return !text.toLowerCase().includes(value.toLowerCase());
    case 'matchFuzzy': return similar(value, text);
    case 'matchRegex': {
      const pattern = condition.pattern === undefined ? (condition.pattern = compile(value)) : condition.pattern;
      const found = pattern && pattern.exec(text);
      if (found) {
        found.forEach((part, i) => seal.vars.strSet(ctx, '$t' + i, part || ''));
        for (const name in found.groups || {}) seal.vars.strSet(ctx, '$t' + name, found.groups[name] || '');
        ok = true;
      }
    }
  }
  if (ok) seal.vars.strSet(ctx, '$t0', text);
  return ok;
};
const pick = (message) => {
  if (!Array.isArray(message)) return String(message || '');
  const options = message.map((item) => [String(item[0]), Math.max(0, Number(item[1] === undefined ? 1 : item[1]) || 0)]);
  let ticket = Math.random() * options.reduce((sum, item) => sum + item[1], 0);
  for (const [text, weight] of options) if ((ticket -= weight) < 0) return text;
  return options.length ? options[0][0] : '';
};
const execute = (ctx, msg, result) => {
  const text = seal.format(ctx, pick(result.message));
  if (result.resultType === 'runText' || !text) return;
  if (result.resultType === 'replyPrivate') seal.replyPerson(ctx, msg, text);
  else if (result.resultType === 'replyGroup') seal.replyGroup(ctx, msg, text);
  else seal.replyToSender(ctx, msg, text);
};
ext.onNotCommandReceived = (ctx, msg) => {
  const text = String(msg.message || '').replace(/\[CQ:at,[^\]]*\]/g, '').trim();
  for (const item of items) {
    if (!item.conditions.every((condition) => accepts(ctx, text, condition))) continue;
    const place = (ctx.group && ctx.group.groupId) || (ctx.player && ctx.player.userId) || '';
    const now = Date.now() / 1000;
    if (item.interval > 2 && now - (lastReply[place] || 0) < item.interval) return;
    lastReply[place] = now;
    let wait = 0;
    for (const result of item.results) {
      wait += Math.max(0, Number(result.delay) || 0);
      if (wait > 0) setTimeout(() => execute(ctx, msg, result), wait * 1000);
      else execute(ctx, msg, result);
    }
    return;
  }
};
)js";
}

struct ReplyCounts { int rules = 0, scripted = 0; };

inline ReplyCounts importReplies(Context& ctx, ReplyManager& manager, std::vector<ReplyItem> items, bool enabled, ImportResult& result) {
    ReplyCounts counts;
    Notes notes;
    std::vector<const ReplyItem*> native, scripted;
    for (auto& item : items) {
        // 排在前面的插件条目会触发的消息，后面的条目也交给插件，才能保持先后次序。
        if (item.simple && std::any_of(scripted.begin(), scripted.end(), [&](const auto* earlier) { return earlier->enabled && mayOverlap(*earlier, item); }))
            item.simple = false;
        (item.simple ? native : scripted).push_back(&item);
    }
    const auto rank = [](const ReplyItem& item) {   // 与 ReplyManager 的排序一致
        int best = 3;
        for (const auto& condition : item.conditions)
            best = (std::min)(best, condition.type == MatchType::kKeyword ? 0 : condition.type == MatchType::kPrefix || condition.type == MatchType::kSuffix ? 1
                : condition.type == MatchType::kSearch ? 2 : 3);
        return best;
    };
    int priority = 100;
    std::vector<const ReplyItem*> level;   // 当前优先级内的规则
    for (const auto* item : native) {
        // 同一优先级内 DiceNext 先看更具体的规则；次序会颠倒时降一级。
        if (std::any_of(level.begin(), level.end(), [&](const auto* earlier) { return rank(*item) < rank(*earlier) && mayOverlap(*earlier, *item); })) {
            --priority; level.clear();
        }
        level.push_back(item);
        ReplyRule rule;
        rule.conditions = item->conditions;
        rule.logic = "and";
        rule.priority = priority;
        rule.enabled = enabled && item->enabled;
        if (item->interval > 2) rule.cooldownSec = static_cast<int>(std::ceil(item->interval));
        for (const auto& text : item->texts) {
            rule.results.push_back(text.text); rule.resultWeights.push_back((std::min)(text.weight, 999999));
            rule.sealTemplate = rule.sealTemplate || text.text.find_first_of("{\\") != std::string::npos || text.text.find("###") != std::string::npos;
        }
        rule.matchType = rule.conditions.front().type; rule.matchContent = rule.conditions.front().content; rule.replyContent = rule.results.front();
        const auto label = item->file + " 第 " + std::to_string(item->index) + " 条";
        if (const auto problem = reply_definition::replyRuleValidate(rule); !problem.empty()) { notes.add("无法保存为 DiceNext 规则：" + problem, label); continue; }
        bool duplicate = false;
        if (manager.addRule(rule, &duplicate) > 0 || duplicate) { if (!duplicate) ++counts.rules; }
        else notes.add("保存规则失败", label, "failed");
    }
    json active = json::array();
    int disabled = 0;
    for (const auto* item : scripted) { if (item->enabled) active.push_back(item->source); else ++disabled; }
    if (disabled) notes.add("已停用的条目含有只能由插件执行的内容，未导入", std::to_string(disabled) + " 条自定义回复");
    if (!active.empty()) {
        std::string body = "// ==UserScript==\n// @name         海豹自定义回复\n// @author       SealDice\n// @version      1.0.0\n"
            "// @description  由海豹数据导入生成：含条件表达式、延迟、私聊或群发结果的自定义回复。\n// ==/UserScript==\n";
        body += "const items = " + active.dump(1, ' ', false, json::error_handler_t::replace) + ";\n" + replyPluginBody();
        const fs::path directory = res::fromUtf8(ctx.hooks.pluginDir), target = directory / (enabled ? "seal-custom-reply.js" : "seal-custom-reply.js.disabled");
        const fs::path other = directory / (enabled ? "seal-custom-reply.js.disabled" : "seal-custom-reply.js");
        const auto existing = fs::exists(target) ? target : fs::exists(other) ? other : fs::path();
        if (!existing.empty() && readFile(existing) == body) counts.scripted = static_cast<int>(active.size());
        else if (!existing.empty() && !ctx.opts.overwrite) notes.add("已有先前生成的插件，未授权覆盖文件", "seal-custom-reply.js", "skipped");
        else if (const auto error = res::writeFile(existing.empty() ? target : existing, body); !error.empty()) notes.add(error, "seal-custom-reply.js", "failed");
        else {
            counts.scripted = static_cast<int>(active.size());
            legacyResourceDetail(result, "seal-custom-reply.js", "success", std::to_string(active.size()) + " 条自定义回复由生成的插件执行，可在插件页停用");
        }
    }
    if (!enabled && !native.empty()) notes.add("海豹中自定义回复总开关是关闭的，规则以停用状态导入", std::to_string(native.size()) + " 条规则");
    notes.flush(result);
    return counts;
}
