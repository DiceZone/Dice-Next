#pragma once
// 海豹规则模板（seal.gameSystem.newTemplate / newTemplateByYaml，V1 与 V2）
// 转成本程序的规则包 JSON。对应不上的字段不写入。
#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <vector>
#include <nlohmann/json.hpp>
#include <yaml-cpp/yaml.h>

namespace dice::seal_rule {

using json = nlohmann::json;

inline json fromYaml(const YAML::Node& node, int depth = 0) {
    if (!node || depth > 16) return nullptr;
    if (node.IsMap()) {
        json out = json::object();
        for (const auto& item : node) out[item.first.as<std::string>("")] = fromYaml(item.second, depth + 1);
        return out;
    }
    if (node.IsSequence()) {
        json out = json::array();
        for (const auto& item : node) out.push_back(fromYaml(item, depth + 1));
        return out;
    }
    return node.IsScalar() ? json(node.as<std::string>("")) : json(nullptr);
}

inline std::string text(const json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end()) return {};
    return it->is_string() ? it->get<std::string>() : it->is_number() ? it->dump() : std::string();
}
inline const json& object(const json& parent, const char* key) {
    static const json empty = json::object();
    const auto it = parent.find(key);
    return it != parent.end() && it->is_object() ? *it : empty;
}
inline std::vector<std::string> strings(const json& parent, const char* key) {
    std::vector<std::string> out;
    const auto it = parent.find(key);
    if (it == parent.end()) return out;
    if (it->is_string()) out.push_back(it->get<std::string>());
    else if (it->is_array()) for (const auto& item : *it) if (item.is_string()) out.push_back(item.get<std::string>());
    return out;
}

inline std::optional<json> convert(const std::string& source) {
    json tmpl = json::parse(source, nullptr, false);
    if (!tmpl.is_object()) {
        try { tmpl = fromYaml(YAML::Load(source)); } catch (...) { return std::nullopt; }
        if (!tmpl.is_object()) return std::nullopt;
    }
    const json& attrs = object(tmpl, "attrs").empty() ? tmpl : object(tmpl, "attrs");
    const json& commands = object(tmpl, "commands");
    const json& set = object(commands, "set").empty() ? object(tmpl, "setConfig") : object(commands, "set");
    const json& show = object(object(commands, "st"), "show").empty() ? object(tmpl, "attrConfig") : object(object(commands, "st"), "show");
    const json& cards = object(commands, "sn").empty() ? object(tmpl, "nameTemplate") : object(commands, "sn");

    json out{{"extends", "none"}};
    for (const char* key : {"name", "fullName", "version"}) if (const auto value = text(tmpl, key); !value.empty()) out[key] = value;
    std::string authors;
    for (const auto& name : strings(tmpl, "authors")) authors += (authors.empty() ? "" : "、") + name;
    if (!authors.empty()) out["author"] = authors;
    if (const auto script = text(tmpl, "initScript"); !script.empty()) out["script"] = script;

    json select = json::object();
    if (const auto keys = strings(set, "keys"); !keys.empty()) select["keys"] = keys;
    if (const auto sides = text(set, "diceSides"); !sides.empty() && sides.size() < 7 && std::all_of(sides.begin(), sides.end(),
            [](unsigned char c) { return std::isdigit(c); })) select["diceSides"] = std::stoi(sides);
    if (const auto tip = text(set, "enableTip"); !tip.empty()) select["tip"] = tip;
    if (!select.empty()) out["set"] = select;

    for (const auto& [from, to] : {std::pair{"alias", "alias"}, {"defaults", "defaults"}, {"defaultsComputed", "derived"}}) {
        const json& values = object(std::string(from) == "alias" ? tmpl : attrs, from);
        if (!values.empty()) out[to] = values;
    }
    // 展示顺序写成属性表；别名和默认值仍在上面的对象里。
    std::vector<std::string> listed;
    const auto canonical = [&](const std::string& name) {
        const auto same = [](std::string a, std::string b) {
            for (auto* each : {&a, &b}) std::transform(each->begin(), each->end(), each->begin(), [](unsigned char c) { return c < 128 ? static_cast<char>(std::tolower(c)) : static_cast<char>(c); });
            return a == b;
        };
        for (const auto& [key, names] : object(tmpl, "alias").items()) {
            if (same(key, name)) return key;
            if (names.is_array()) for (const auto& each : names) if (each.is_string() && same(each.get<std::string>(), name)) return key;
        }
        return name;
    };
    json attributes = json::array();
    const auto entry = [&](const std::string& raw) -> json& {
        const auto name = canonical(raw);
        const auto found = std::find(listed.begin(), listed.end(), name);
        if (found != listed.end()) return attributes[static_cast<size_t>(found - listed.begin())];
        listed.push_back(name);
        attributes.push_back({{"name", name}});
        return attributes.back();
    };
    for (const auto& name : strings(show, "top")) { auto& item = entry(name); item["show"] = "{" + item["name"].get<std::string>() + "}"; }   // 没有录入也列出
    for (const char* key : {"showValueAs", "showAs"}) for (const auto& [name, value] : object(show, key).items())
        if (name != "*" && value.is_string()) entry(name)["show"] = value;
    for (const auto& name : strings(show, "ignores")) entry(name)["hidden"] = true;
    if (!attributes.empty()) out["attributes"] = attributes;

    json names = json::object();
    for (const auto& [name, card] : cards.items()) {
        const auto body = card.is_string() ? card.get<std::string>() : card.is_object() ? text(card, "template") : std::string();
        if (!body.empty()) names[name] = body;
    }
    if (!names.empty()) out["sn"] = names;
    return out;
}

}  // namespace dice::seal_rule
