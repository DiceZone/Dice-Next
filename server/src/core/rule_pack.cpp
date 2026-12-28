#include "rule_pack.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <set>
#include <zlib.h>

namespace dice::rule_pack {
namespace {

std::string lower(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}
std::string trim(const std::string& text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}
std::string text(const json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end()) return {};
    if (it->is_string()) return trim(it->get<std::string>());
    return it->is_number() ? it->dump() : std::string();
}
const json* child(const json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_object() ? &*it : nullptr;
}
std::vector<std::string> strings(const json& value) {
    std::vector<std::string> out;
    if (value.is_string()) { if (auto one = trim(value.get<std::string>()); !one.empty()) out.push_back(one); }
    else if (value.is_array()) for (const auto& item : value)
        if (item.is_string()) if (auto one = trim(item.get<std::string>()); !one.empty()) out.push_back(one);
    return out;
}
std::vector<std::string> strings(const json& object, const char* key) {
    const auto it = object.find(key);
    return it == object.end() ? std::vector<std::string>{} : strings(*it);
}
std::map<std::string, std::string> stringMap(const json& object, const char* key) {
    std::map<std::string, std::string> out;
    if (const auto* values = child(object, key)) for (const auto& [name, value] : values->items())
        if (value.is_string() && !trim(name).empty() && !value.get_ref<const std::string&>().empty()) out[trim(name)] = value.get<std::string>();
    return out;
}
std::optional<int> wholeNumber(const json& value) {
    if (value.is_number_integer()) {
        const auto number = value.get<long long>();
        if (number >= -1000000000LL && number <= 1000000000LL) return static_cast<int>(number);
    }
    if (value.is_number_float()) return static_cast<int>(value.get<double>());
    if (!value.is_string()) return std::nullopt;
    const auto literal = trim(value.get<std::string>());
    const size_t start = !literal.empty() && (literal[0] == '-' || literal[0] == '+') ? 1 : 0;
    if (literal.size() == start || literal.size() > 9 || literal.find_first_not_of("0123456789", start) != std::string::npos) return std::nullopt;
    return std::stoi(literal);
}

// 整个对象按键合并的字段；其余字段整体替换。
constexpr std::array kKeyed{"alias", "defaults", "derived", "computed", "help", "entries", "texts", "decks", "create", "options"};

void mergeKeys(json& base, const json& over) {
    if (!base.is_object()) base = json::object();
    for (const auto& [key, value] : over.items()) {
        if (value.is_null()) base.erase(key);
        else base[key] = value;
    }
}
void mergeAttributes(json& base, const json& over) {
    if (!base.is_array()) base = json::array();
    for (const auto& item : over) {
        if (!item.is_object()) continue;
        const auto name = text(item, "name");
        const auto found = std::find_if(base.begin(), base.end(), [&](const json& old) { return old.is_object() && text(old, "name") == name; });
        if (item.value("removed", false)) { if (found != base.end()) base.erase(found); }
        else if (found == base.end()) base.push_back(item);
        else mergeKeys(*found, item);
    }
}

/// 从 @p from 起找 @p name；英文名称须是完整的词。
size_t findName(const std::string& expression, const std::string& name, size_t from) {
    if (name.empty()) return std::string::npos;
    const auto word = [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '$' || c >= 0x80; };
    for (size_t at = from; (at = expression.find(name, at)) != std::string::npos; at += name.size()) {
        if (static_cast<unsigned char>(name[0]) >= 0x80 || name[0] == '(') return at;
        const bool left = at > 0 && word(static_cast<unsigned char>(expression[at - 1]));
        const bool right = at + name.size() < expression.size() && word(static_cast<unsigned char>(expression[at + name.size()]));
        if (!left && !right) return at;
    }
    return std::string::npos;
}

constexpr char kDigits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

std::string base64Url(const std::string& bytes) {
    std::string out;
    unsigned buffer = 0;
    int bits = 0;
    for (const unsigned char c : bytes) {
        buffer = (buffer << 8) | c;
        for (bits += 8; bits >= 6; bits -= 6) out += kDigits[(buffer >> (bits - 6)) & 63];
    }
    if (bits > 0) out += kDigits[(buffer << (6 - bits)) & 63];
    return out;
}
int digit(char c) {
    if (c == '+') c = '-';
    if (c == '/') c = '_';
    const auto* found = std::find(std::begin(kDigits), std::end(kDigits) - 1, c);
    return found == std::end(kDigits) - 1 ? -1 : static_cast<int>(found - std::begin(kDigits));
}

}  // namespace

bool mentionsAny(const std::string& expression, const std::vector<std::string>& names) {
    return std::any_of(names.begin(), names.end(), [&](const std::string& name) { return findName(expression, name, 0) != std::string::npos; });
}
std::string replaceName(std::string expression, const std::string& name, const std::string& value) {
    for (size_t at = 0; (at = findName(expression, name, at)) != std::string::npos; at += value.size()) expression.replace(at, name.size(), value);
    return expression;
}

bool Check::mentions(const std::vector<std::string>& names) const {
    const auto in = [&](const std::string& expression) { return mentionsAny(expression, names); };
    return in(dice) || in(bonus) || in(penalty) || in(total)
        || std::any_of(levels.begin(), levels.end(), [&](const Level& level) { return in(level.when); });
}
bool Check::usesTarget() const { return mentions({"难度", "難度", "dc"}); }
bool Check::usesModifier() const { return mentions({"加值", "mod"}); }

const Attribute* Rule::attribute(const std::string& canonicalName) const {
    const auto at = order(canonicalName);
    return at < attributes.size() ? &attributes[at] : nullptr;
}
size_t Rule::order(const std::string& canonicalName) const {
    return static_cast<size_t>(std::find_if(attributes.begin(), attributes.end(),
        [&](const Attribute& attribute) { return attribute.name == canonicalName; }) - attributes.begin());
}
std::optional<std::string> Rule::canonical(const std::string& name) const {
    const auto it = alias.find(lower(name));
    return it == alias.end() ? std::nullopt : std::optional<std::string>(it->second);
}

bool protectedCommand(const std::string& name) {
    static const std::set<std::string> names{"bot", "boton", "botoff", "set", "setrule", "master", "admin", "dismiss",
        "system", "help", "helpdoc", "plugin", "mod", "trust", "log", "alias", "lang", "bind", "feedback", "notice"};
    return names.count(lower(name)) != 0;
}

json merge(json base, const json& over) {
    if (!base.is_object()) base = json::object();
    if (!over.is_object()) return base;
    for (const auto& [key, value] : over.items()) {
        if (value.is_null()) { base.erase(key); continue; }
        if (value.is_object() && std::find(kKeyed.begin(), kKeyed.end(), key) != kKeyed.end()) mergeKeys(base[key], value);
        else if (key == "attributes" && value.is_array()) mergeAttributes(base[key], value);
        else if (key == "commands" && value.is_object()) {
            auto& commands = base[key];
            if (!commands.is_object()) commands = json::object();
            for (const char* part : {"add", "alias"}) if (const auto* items = child(value, part)) mergeKeys(commands[part], *items);
            auto disabled = strings(commands, "disable");
            for (const auto& name : strings(value, "disable"))
                if (std::find(disabled.begin(), disabled.end(), name) == disabled.end()) disabled.push_back(name);
            if (!disabled.empty()) commands["disable"] = disabled;
        } else if (key == "check" && value.is_object() && !value.contains("dice") && !value.contains("levels")) {
            mergeKeys(base[key], value);   // 只改某一项，如 reply 或 dc
        } else if (key == "set" && value.is_object()) mergeKeys(base[key], value);
        else base[key] = value;
    }
    return base;
}

json resolve(const json& pack, const std::function<const json*(const std::string&)>& find) {
    static const std::set<std::string> roots{"coc7", "coc7r", "dnd", "dnd5e"};
    std::vector<json> chain{pack.is_object() ? pack : json::object()};
    std::set<std::string> seen{lower(text(chain.front(), "name"))};
    bool coc = true;
    while (chain.size() < 8) {
        const auto& current = chain.back();
        const bool stated = current.contains("extends");
        const auto base = lower(text(current, "extends"));
        if (stated && (base.empty() || base == "none")) { coc = false; break; }
        const auto* check = child(current, "check");
        if (!stated && check && (check->contains("dice") || check->contains("levels"))) { coc = false; break; }
        if (!stated && (roots.count(lower(text(current, "name"))) || current.contains("mechanics"))) break;
        const auto wanted = stated ? base == "coc" ? std::string("coc7") : base : std::string("coc7");
        const json* parent = find ? find(wanted) : nullptr;
        if (!parent || !seen.insert(lower(text(*parent, "name"))).second) break;
        chain.push_back(*parent);
    }
    json merged = json::object();
    for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
        auto part = *it;
        part.erase("extends");
        if (it != chain.rend() - 1) for (const char* own : {"set", "name", "fullName", "description", "author", "version", "mechanics", "options"}) part.erase(own);
        merged = merge(std::move(merged), part);
    }
    if (const auto it = chain.front().find("extends"); it != chain.front().end()) merged["extends"] = *it;
    merged["__coc"] = coc;
    return merged;
}

Rule parse(const json& pack, const Canonicalize& builtin) {
    Rule rule;
    if (!pack.is_object()) return rule;
    const auto global = [&](const std::string& name) { return builtin ? builtin(name) : name; };
    rule.source = pack;
    rule.name = text(pack, "name");
    rule.fullName = text(pack, "fullName");
    if (rule.fullName.empty()) rule.fullName = rule.name;
    rule.version = text(pack, "version");
    rule.author = text(pack, "author");
    rule.description = text(pack, "description");
    rule.mechanics = text(pack, "mechanics");
    if (const auto* options = child(pack, "options")) for (const auto& [name, value] : options->items())
        if (value.is_boolean()) rule.options[name] = value.get<bool>();
    rule.script = text(pack, "script");
    const auto* check = child(pack, "check");
    rule.coc = pack.value("__coc", !(check && (check->contains("dice") || check->contains("levels"))));
    if (const auto* set = child(pack, "set")) {
        rule.keys = strings(*set, "keys");
        if (const auto sides = set->find("diceSides"); sides != set->end()) rule.diceSides = std::clamp(wholeNumber(*sides).value_or(0), 0, 1000000);
        rule.tip = text(*set, "tip");
    }

    // 沿用 COC7 的规则与内置功能（.sc、自动计算等）共用属性，名称须与内置一致。
    const auto own = [&](const std::string& name) { return rule.coc ? global(name) : name; };
    const auto addAlias = [&](const std::string& name, const std::string& canonical) {
        if (!name.empty() && !canonical.empty()) rule.alias.emplace(lower(name), canonical);
    };
    if (const auto it = pack.find("attributes"); it != pack.end() && it->is_array()) for (const auto& item : *it) {
        if (!item.is_object()) continue;
        Attribute attribute;
        const auto written = text(item, "name");
        attribute.name = own(written);
        if (attribute.name.empty() || attribute.name.starts_with("__") || rule.attribute(attribute.name)) continue;
        attribute.alias = strings(item, "alias");
        if (written != attribute.name) attribute.alias.push_back(written);
        attribute.group = text(item, "group");
        if (const auto value = item.find("value"); value != item.end()) {
            attribute.value = wholeNumber(*value);
            if (!attribute.value && value->is_string()) attribute.formula = trim(value->get<std::string>());
        }
        attribute.maximum = text(item, "max");
        attribute.create = text(item, "create");
        attribute.show = text(item, "show");
        attribute.hidden = item.value("hidden", false);
        rule.attributes.push_back(std::move(attribute));
    }
    // 规范名优先于别名：某项的别名恰好是另一项的名称时，按那一项处理。
    for (const auto& attribute : rule.attributes) addAlias(attribute.name, attribute.name);
    const auto* legacyAlias = child(pack, "alias");
    if (legacyAlias) for (const auto& [name, unused] : legacyAlias->items()) addAlias(trim(name), own(trim(name)));
    for (const auto& attribute : rule.attributes) for (const auto& name : attribute.alias) addAlias(name, attribute.name);
    if (legacyAlias) for (const auto& [name, names] : legacyAlias->items()) for (const auto& other : strings(names)) addAlias(other, own(trim(name)));

    const auto canonical = [&](const std::string& name) { return rule.canonical(name).value_or(global(name)); };
    std::set<std::string> stated;   // 属性表写了数值的项目，不再看旧字段
    for (const auto& attribute : rule.attributes) {
        if (attribute.value || !attribute.formula.empty()) stated.insert(attribute.name);
        if (attribute.value) rule.defaults[attribute.name] = *attribute.value;
        if (!attribute.formula.empty()) rule.derived[attribute.name] = attribute.formula;
        if (!attribute.maximum.empty()) rule.maxima[attribute.name] = attribute.maximum;
    }
    if (const auto* defaults = child(pack, "defaults")) for (const auto& [name, value] : defaults->items())
        if (const auto number = wholeNumber(value); number && !stated.count(canonical(name))) rule.defaults.emplace(canonical(name), *number);
    for (const auto& [name, formula] : stringMap(pack, "derived"))
        if (!stated.count(canonical(name))) rule.derived.emplace(canonical(name), trim(formula));
    // computed 是旧字段：生命、理智、魔法表示上限，其余表示没有录入时的算式。
    static const std::set<std::string> vitals{"生命值", "生命", "hp", "理智", "san", "魔法值", "魔法", "mp"};
    for (const auto& [name, formula] : stringMap(pack, "computed")) {
        if (vitals.count(lower(name))) rule.maxima.emplace(canonical(name), trim(formula));
        else if (!stated.count(canonical(name))) rule.derived.emplace(canonical(name), trim(formula));
    }

    if (check) {
        auto& target = rule.check;
        target.dice = text(*check, "dice");
        target.bonus = text(*check, "bonus");
        target.penalty = text(*check, "penalty");
        target.total = text(*check, "total");
        target.target = text(*check, "dc");
        target.reply = check->value("reply", json()).is_string() ? (*check)["reply"].get<std::string>() : std::string();
        for (const auto& name : strings(*check, "commands")) if (!protectedCommand(name)) target.commands.push_back(lower(name));
        if (const auto levels = check->find("levels"); levels != check->end() && levels->is_array())
            for (const auto& item : *levels) if (item.is_object()) {
                Level level{text(item, "when"), text(item, "name"), {}, lower(text(item, "grade"))};
                if (const auto extra = item.find("text"); extra != item.end() && extra->is_string()) level.text = extra->get<std::string>();
                target.levels.push_back(std::move(level));
            }
        if (target.custom() && target.dice.empty()) target.dice = "1d" + std::to_string(rule.diceSides > 0 ? rule.diceSides : 100);
    }

    if (const auto it = pack.find("sn"); it != pack.end()) {
        if (it->is_string() && !trim(it->get<std::string>()).empty()) rule.nameCards.push_back({{}, trim(it->get<std::string>())});
        else if (it->is_object()) for (const auto& [name, card] : it->items())
            if (card.is_string() && !trim(card.get<std::string>()).empty()) rule.nameCards.push_back({name, trim(card.get<std::string>())});
    }
    if (const auto* commands = child(pack, "commands")) {
        if (const auto* add = child(*commands, "add")) for (const auto& [rawName, value] : add->items()) {
            const auto name = trim(rawName);
            if (name.empty() || name.find_first_of(" \t\r\n") != std::string::npos || protectedCommand(name)) continue;
            Command command;
            if (value.is_string()) command.output = value.get<std::string>();
            else if (value.is_object()) {
                if (const auto body = value.find("output"); body != value.end() && body->is_string()) command.output = body->get<std::string>();
                if (const auto body = value.find("script"); body != value.end() && body->is_string()) command.script = body->get<std::string>();
                command.help = text(value, "help");
            }
            if (command.output.empty() && command.script.empty()) continue;
            if (!command.help.empty()) rule.help[name] = command.help;
            rule.commands[name] = std::move(command);
        }
        for (const auto& [name, target] : stringMap(*commands, "alias")) if (!protectedCommand(name)) rule.commandAlias[name] = trim(target);
        for (const auto& name : strings(*commands, "disable")) if (!protectedCommand(name)) rule.disabled.push_back(lower(name));
    }
    for (const auto& [topic, content] : stringMap(pack, "help")) rule.help[topic] = content;
    rule.entries = stringMap(pack, "entries");
    rule.texts = stringMap(pack, "texts");
    if (const auto* decks = child(pack, "decks")) for (const auto& [name, cards] : decks->items())
        if (auto items = strings(cards); !items.empty()) rule.decks[trim(name)] = std::move(items);
    for (const auto& attribute : rule.attributes) if (!attribute.create.empty()) rule.create["pc"].push_back({attribute.name, attribute.create});
    if (const auto* create = child(pack, "create")) for (const auto& [name, items] : create->items()) {
        if (!items.is_object()) continue;
        auto& preset = rule.create[lower(trim(name))];
        for (const auto& [attribute, source] : stringMap(*create, name.c_str())) {
            const auto key = canonical(attribute);
            const auto old = std::find_if(preset.begin(), preset.end(), [&](const CreateItem& item) { return item.attribute == key; });
            if (old == preset.end()) preset.push_back({key, trim(source)});
            else old->source = trim(source);
        }
        std::stable_sort(preset.begin(), preset.end(), [&](const CreateItem& a, const CreateItem& b) { return rule.order(a.attribute) < rule.order(b.attribute); });
    }
    return rule;
}

std::vector<Problem> validate(const json& pack) {
    std::vector<Problem> problems;
    if (!pack.is_object()) return {{"not_object", {}}};
    if (text(pack, "name").empty()) problems.push_back({"no_name", {}});
    if (const auto* set = child(pack, "set")) for (const auto& key : strings(*set, "keys"))
        if (key.size() > 64 || key.find_first_of(" \t\r\n") != std::string::npos) problems.push_back({"bad_key", key});
    std::map<std::string, std::string> owners;
    if (const auto it = pack.find("attributes"); it != pack.end()) {
        if (!it->is_array()) problems.push_back({"attributes_not_list", {}});
        else for (const auto& item : *it) {
            const auto name = item.is_object() ? text(item, "name") : std::string();
            if (name.empty()) { problems.push_back({"attribute_no_name", {}}); continue; }
            auto names = strings(item, "alias");
            names.insert(names.begin(), name);
            for (const auto& each : names) {
                const auto [owner, added] = owners.emplace(lower(each), name);
                if (!added && owner->second != name) problems.push_back({"alias_used", each});
                else if (!added && each == name) problems.push_back({"attribute_twice", name});
            }
        }
    }
    if (const auto* check = child(pack, "check")) if (const auto it = check->find("levels"); it != check->end() && it->is_array()) {
        for (size_t i = 0; i < it->size(); ++i) {
            const auto& level = (*it)[i];
            if (!level.is_object() || text(level, "name").empty()) problems.push_back({"level_no_name", std::to_string(i + 1)});
            else if (text(level, "when").empty() && i + 1 < it->size()) problems.push_back({"level_unreachable", text(level, "name")});
        }
    }
    if (const auto* commands = child(pack, "commands")) {
        for (const char* part : {"add", "alias"}) if (const auto* items = child(*commands, part)) for (const auto& [name, value] : items->items()) {
            if (protectedCommand(name)) problems.push_back({"command_protected", name});
            else if (trim(name).find_first_of(" \t\r\n") != std::string::npos) problems.push_back({"command_space", name});
        }
        for (const auto& name : strings(*commands, "disable")) if (protectedCommand(name)) problems.push_back({"command_protected", name});
    }
    return problems;
}

bool looksLikePack(const json& value) {
    if (!value.is_object()) return false;
    for (const char* key : {"set", "alias", "attributes", "defaults", "derived", "computed", "check", "commands", "entries", "help", "create", "successLevels"})
        if (value.contains(key)) return true;
    return false;
}

std::string encodeShare(const json& pack) {
    auto plain = pack;
    if (plain.is_object()) for (auto it = plain.begin(); it != plain.end();) it = it.key().starts_with("__") ? plain.erase(it) : std::next(it);
    const auto body = plain.dump(-1, ' ', false, json::error_handler_t::replace);
    if (body.size() > kMaxPackBytes) return {};
    uLongf size = compressBound(static_cast<uLong>(body.size()));
    std::string packed(size, '\0');
    if (compress2(reinterpret_cast<Bytef*>(packed.data()), &size, reinterpret_cast<const Bytef*>(body.data()),
                  static_cast<uLong>(body.size()), Z_BEST_COMPRESSION) != Z_OK) return {};
    packed.resize(size);
    return kSharePrefix + base64Url(packed);
}

std::optional<json> decodeShare(const std::string& input) {
    const auto start = input.find(kSharePrefix);
    if (start == std::string::npos) return std::nullopt;
    std::string bytes;
    unsigned buffer = 0;
    int bits = 0;
    // 聊天软件可能在长文字中间换行，跳过空白。
    for (size_t at = start + std::string(kSharePrefix).size(); at < input.size(); ++at) {
        const char c = input[at];
        if (c == '\r' || c == '\n' || c == ' ' || c == '\t') continue;
        const int value = digit(c);
        if (value < 0) break;
        buffer = (buffer << 6) | static_cast<unsigned>(value);
        if ((bits += 6) >= 8) { bits -= 8; bytes += static_cast<char>((buffer >> bits) & 255); }
        if (bytes.size() > kMaxPackBytes) return std::nullopt;
    }
    std::string body;
    z_stream stream{};
    if (bytes.empty() || inflateInit(&stream) != Z_OK) return std::nullopt;
    stream.next_in = reinterpret_cast<Bytef*>(bytes.data());
    stream.avail_in = static_cast<uInt>(bytes.size());
    std::array<char, 16384> chunk{};
    int status = Z_OK;
    while (status == Z_OK && body.size() <= kMaxPackBytes) {
        stream.next_out = reinterpret_cast<Bytef*>(chunk.data());
        stream.avail_out = static_cast<uInt>(chunk.size());
        status = inflate(&stream, Z_NO_FLUSH);
        const auto produced = chunk.size() - stream.avail_out;
        body.append(chunk.data(), produced);
        if (status == Z_OK && produced == 0 && stream.avail_in == 0) break;
    }
    inflateEnd(&stream);
    if (status != Z_STREAM_END || body.size() > kMaxPackBytes) return std::nullopt;
    auto pack = json::parse(body, nullptr, false);
    return pack.is_object() ? std::optional<json>(std::move(pack)) : std::nullopt;
}

const std::vector<std::string>& starterKinds() {
    static const std::vector<std::string> kinds{"house", "percentile", "d20", "pool", "2d6", "3d6", "fate", "blank"};
    return kinds;
}

json starter(const std::string& kind, const std::function<std::string(const std::string&)>& label) {
    // 变量名称随语言换成中文或英文写法。
    const auto local = [&](std::string expression) {
        for (const auto& [name, key] : {std::pair{"出目", "var_roll"}, {"技能", "var_skill"}, {"结果", "var_total"}, {"难度", "var_dc"}})
            expression = replaceName(expression, name, label(key));
        return expression;
    };
    const auto level = [&](const char* when, const char* name, const char* grade) {
        json out{{"name", label(name)}, {"grade", grade}};
        if (*when) out["when"] = local(when);
        return out;
    };
    const auto attribute = [&](const char* name, const char* group, json fields) {
        fields["name"] = label(name);
        fields["group"] = label(group);
        return fields;
    };
    json pack{{"version", "1.0.0"}, {"set", {{"keys", json::array()}, {"diceSides", 100}}}};
    json check;
    if (kind == "percentile") {
        check = {{"dice", "1d100"}, {"bonus", "b"}, {"penalty", "p"}, {"levels", {
            level("出目 == 1", "critical", "critical"), level("出目 == 100", "fumble", "fumble"),
            level("出目 <= 技能/5", "extreme", "extreme"), level("出目 <= 技能/2", "hard", "hard"),
            level("出目 <= 技能", "success", "success"), level("", "failure", "failure")}}};
        pack["attributes"] = {attribute("strength", "abilities", {{"create", "3d6*5"}}), attribute("agility", "abilities", {{"create", "3d6*5"}}),
                              attribute("investigate", "skills", {{"value", 25}})};
    } else if (kind == "d20") {
        pack["set"]["diceSides"] = 20;
        check = {{"dice", "1d20"}, {"bonus", "2d20kh1"}, {"penalty", "2d20kl1"}, {"total", local("出目 + 技能")}, {"levels", {
            level("出目 == 20", "critical", "critical"), level("出目 == 1", "fumble", "fumble"),
            level("结果 >= 难度", "success", "success"), level("", "failure", "failure")}}};
        pack["attributes"] = {attribute("strength", "abilities", {{"create", "4d6kh3"}}), attribute("agility", "abilities", {{"create", "4d6kh3"}}),
                              attribute("athletics", "skills", {{"value", "floor((" + label("strength") + " - 10) / 2)"}})};
    } else if (kind == "pool") {
        pack["set"]["diceSides"] = 6;
        check = {{"dice", local("(技能)a11k5m6")}, {"dc", "1"}, {"levels", {
            level("出目 >= 难度 + 2", "critical", "critical"), level("出目 >= 难度", "success", "success"), level("", "failure", "failure")}}};
        pack["attributes"] = {attribute("strength", "abilities", {{"value", 2}}), attribute("agility", "abilities", {{"value", 2}})};
    } else if (kind == "2d6") {
        pack["set"]["diceSides"] = 6;
        check = {{"dice", "2d6"}, {"bonus", "3d6kh2"}, {"penalty", "3d6kl2"}, {"total", local("出目 + 技能")}, {"levels", {
            level("结果 >= 10", "full", "extreme"), level("结果 >= 7", "partial", "success"), level("", "failure", "failure")}}};
        pack["attributes"] = {attribute("strength", "abilities", {{"value", 0}}), attribute("agility", "abilities", {{"value", 0}})};
    } else if (kind == "3d6") {
        pack["set"]["diceSides"] = 6;
        check = {{"dice", "3d6"}, {"levels", {
            level("出目 <= 4", "critical", "critical"), level("出目 >= 17", "fumble", "fumble"),
            level("出目 <= 技能", "success", "success"), level("", "failure", "failure")}}};
        pack["attributes"] = {attribute("strength", "abilities", {{"value", 10}}), attribute("agility", "abilities", {{"value", 10}})};
    } else if (kind == "fate") {
        pack["set"]["diceSides"] = 6;
        check = {{"dice", "f"}, {"total", local("出目 + 技能")}, {"dc", "0"}, {"levels", {
            level("结果 >= 难度 + 3", "critical", "critical"), level("结果 >= 难度", "success", "success"), level("", "failure", "failure")}}};
        pack["attributes"] = {attribute("strength", "abilities", {{"value", 0}}), attribute("agility", "abilities", {{"value", 0}})};
    } else if (kind == "house") pack["extends"] = "coc7";
    else pack["extends"] = "none";
    if (!check.is_null()) pack["check"] = std::move(check);
    return pack;
}

}  // namespace dice::rule_pack
