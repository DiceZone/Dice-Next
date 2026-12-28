#include "deck_document.h"
#include "../../../third_party/tomlplusplus/toml.hpp"

#include <yaml-cpp/yaml.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <sstream>
#include <stdexcept>

namespace dice::deck_files {
namespace {

using json = nlohmann::json;

std::string extension(std::string_view name) {
    const auto dot = name.rfind('.');
    std::string out(dot == std::string_view::npos ? std::string_view() : name.substr(dot));
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return out;
}

/// 去掉 // 与 /* */ 注释，以及 ] } 前多余的逗号。字符串内的文字不变。
std::string strictJson(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    bool quoted = false;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (quoted) {
            out += c;
            if (c == '\\' && i + 1 < text.size()) out += text[++i];
            else if (c == '"') quoted = false;
        } else if (c == '/' && text.compare(i, 2, "//") == 0) {
            while (i + 1 < text.size() && text[i + 1] != '\n') ++i;
        } else if (c == '/' && text.compare(i, 2, "/*") == 0) {
            const size_t end = text.find("*/", i + 2);
            if (end == std::string::npos) break;
            i = end + 1;
            out += ' ';
        } else {
            if (c == ']' || c == '}') {
                const size_t last = out.find_last_not_of(" \t\r\n");
                if (last != std::string::npos && out[last] == ',') out[last] = ' ';
            }
            quoted = c == '"';
            out += c;
        }
    }
    return out;
}

/// 统一引用写法：{$牌堆} 等同 {牌堆}；SinaNya 的放回与不放回标记和 Dice! 相反。
std::string references(const std::string& text, const json& decks, bool reversed) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        if (text.compare(i, 6, "[name]") == 0) { out += "{nick}"; i += 6; continue; }
        if (text.compare(i, 10, "【name】") == 0) { out += "{nick}"; i += 10; continue; }
        const size_t end = text[i] == '{' && (i == 0 || text[i - 1] != '\\') ? text.find_first_of("{}", i + 1) : std::string::npos;
        if (end == std::string::npos || text[end] != '}') { out += text[i++]; continue; }
        const std::string inner = text.substr(i + 1, end - i - 1);
        const bool marked = !inner.empty() && (inner[0] == '$' || inner[0] == '%');
        const std::string name = inner.substr(marked ? 1 : 0);
        if (decks.contains(name)) out += ((inner[0] == '%') != reversed ? "{%" : "{") + name + "}";
        else out += inner == "player" ? "{nick}" : "{" + inner + "}";
        i = end + 1;
    }
    return out;
}

void normalize(json& document, bool reversed) {
    const json names = document;
    for (auto& [name, cards] : document.items())
        if (cards.is_array() && !name.starts_with("_"))
            for (auto& card : cards) if (card.is_string()) card = references(card.get<std::string>(), names, reversed);
}

void setInfo(json& document, const char* key, const std::string& value) {
    if (!value.empty()) document[key] = json::array({value});
}

json parseYaml(const std::string& text) {
    const YAML::Node root = YAML::Load(text);
    if (!root.IsMap()) throw std::runtime_error("YAML 牌堆的顶层必须是键值对");
    const auto scalar = [&](const char* key) { return root[key] && root[key].IsScalar() ? root[key].as<std::string>() : std::string(); };
    json document = json::object();
    const std::string command = scalar("command");
    for (const auto& entry : root) {
        if (!entry.first.IsScalar() || !entry.second.IsSequence()) continue;
        const auto key = entry.first.as<std::string>();
        json cards = json::array();
        for (const auto& card : entry.second) if (card.IsScalar()) cards.push_back(card.as<std::string>());
        if (cards.empty()) continue;
        if (key == "default" && !command.empty()) document[command] = cards;
        document[key] = std::move(cards);
    }
    if (document.contains("default") && !command.empty()) document["_export"] = json::array({command});
    normalize(document, true);
    setInfo(document, "_title", scalar("name"));
    setInfo(document, "_author", scalar("author"));
    setInfo(document, "_version", scalar("version"));
    setInfo(document, "_brief", scalar("desc"));
    return document;
}

json parseToml(const std::string& text) {
    std::ostringstream serialized;
    serialized << toml::json_formatter{toml::parse(text)};
    const json root = json::parse(serialized.str());
    json document = json::object(), listed = json::array();
    bool partial = false;
    const auto add = [&](const std::string& name, const json& options, bool visible) {
        json cards = json::array();
        if (options.is_array()) for (const auto& card : options) if (card.is_string()) cards.push_back(card);
        if (cards.empty()) return;
        document[name] = std::move(cards);
        if (visible) listed.push_back(name); else partial = true;
    };
    if (root.contains("decks") && root["decks"].is_object())
        for (const auto& [name, cards] : root["decks"].items()) add(name, cards, !name.starts_with("_"));
    for (const auto& [name, deck] : root.items()) {
        if (name == "meta" || name == "decks" || !deck.is_object() || !deck.contains("options")) continue;
        const auto flag = [&deck](const char* key) { return deck.contains(key) && deck[key].is_boolean() && deck[key].get<bool>(); };
        const bool visible = flag("export") && flag("visible");
        add(name, deck["options"], visible);
        if (deck.contains("aliases") && deck["aliases"].is_array() && document.contains(name))
            for (const auto& alias : deck["aliases"])
                if (alias.is_string()) add(alias.get<std::string>(), json::array({"{" + name + "}"}), visible);
    }
    if (partial) document["_export"] = std::move(listed);
    normalize(document, false);
    if (root.contains("meta") && root["meta"].is_object()) {
        const auto& meta = root["meta"];
        const auto value = [&meta](const char* key) {
            if (!meta.contains(key)) return std::string();
            if (meta[key].is_string()) return meta[key].get<std::string>();
            std::string joined;
            if (meta[key].is_array()) for (const auto& item : meta[key])
                if (item.is_string()) joined += (joined.empty() ? "" : " / ") + item.get<std::string>();
            return joined;
        };
        setInfo(document, "_title", value("title"));
        setInfo(document, "_author", value(meta.contains("authors") ? "authors" : "author"));
        setInfo(document, "_version", value("version"));
        setInfo(document, "_date", value("date"));
        setInfo(document, "_brief", value("desc"));
    }
    return document;
}

}  // namespace

bool isDeckFilename(std::string_view name) {
    const auto ext = extension(name);
    return ext == ".json" || ext == ".jsonc" || ext == ".yaml" || ext == ".yml" || ext == ".toml";
}

std::string jsonFilename(const std::string& name) {
    return isDeckFilename(name) ? name.substr(0, name.rfind('.')) + ".json" : name;
}

json parseDeck(std::string_view filename, const std::string& text) {
    const auto ext = extension(filename);
    json document;
    if (ext == ".toml") document = parseToml(text);
    else if (ext == ".yaml" || ext == ".yml") document = parseYaml(text);
    else {
        document = json::parse(text, nullptr, false);
        if (document.is_discarded()) document = json::parse(strictJson(text));
        if (document.is_object()) normalize(document, false);
    }
    static constexpr std::array<std::string_view, 7> info{"_title", "_author", "_version", "_date", "_brief", "_export", "_license"};
    bool found = false;
    if (document.is_object()) for (const auto& [name, cards] : document.items())
        found = found || (cards.is_array() && !cards.empty() && std::find(info.begin(), info.end(), name) == info.end());
    if (!found) throw std::runtime_error("文件中没有牌堆");
    return document;
}

DeckFileInfo deckInfo(const json& document) {
    const auto text = [&document](const char* key, const char* separator) {
        std::string out;
        if (!document.contains(key)) return out;
        const auto& value = document[key];
        if (value.is_string()) return value.get<std::string>();
        if (value.is_array()) for (const auto& item : value)
            if (item.is_string()) out += (out.empty() ? "" : separator) + item.get<std::string>();
        return out;
    };
    return {text("_title", " / "), text("_author", " / "), text("_version", " / "), text("_date", " / "), text("_brief", "\n")};
}

std::vector<std::string> listedDecks(const json& document) {
    std::vector<std::string> out;
    for (const char* key : {"_export", "_exports", "_keys"})
        if (document.contains(key) && document[key].is_array())
            for (const auto& name : document[key]) if (name.is_string()) out.push_back(name.get<std::string>());
    return out;
}

}  // namespace dice::deck_files
