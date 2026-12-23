#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

// 把跑团日志里每条骰娘回复的 commandInfo 汇总成每个角色的检定统计（.log stat）。
// 只认结构化结果，不解析回复文本：骰主改了成功/失败的文案也不影响统计。
namespace dice::log_roll_stats {

struct Skill {
    std::string name;
    int success = 0, failure = 0;
};

struct Character {
    std::string name;
    int success = 0, critical = 0;   // success 含大成功
    int failure = 0, fumble = 0;     // failure 含大失败
    int rolls = 0;                   // 没有成败的掷骰（.r、DND 检定等）
    std::vector<Skill> skills;       // 按首次出现排列
    std::optional<int> sanBefore, sanAfter;

    int checks() const { return success + failure; }
    std::string rate() const {
        if (checks() == 0) return "0%";
        const int tenths = (success * 1000 + checks() / 2) / checks();
        return std::to_string(tenths / 10) + (tenths % 10 ? "." + std::to_string(tenths % 10) : "") + "%";
    }
};

template <class Canonical>
std::vector<Character> collect(const std::vector<std::string>& commandInfos, Canonical canonical) {
    std::vector<Character> characters;
    for (const auto& text : commandInfos) {
        const auto info = nlohmann::json::parse(text, nullptr, false);
        if (!info.is_object() || !info.contains("items") || !info["items"].is_array()) continue;
        const auto textOf = [](const nlohmann::json& object, const char* key) {
            const auto it = object.find(key);
            return it != object.end() && it->is_string() ? it->template get<std::string>() : std::string();
        };
        const auto numberOf = [](const nlohmann::json& object, const char* key) -> std::optional<int> {
            const auto it = object.find(key);
            if (it == object.end() || !it->is_number()) return std::nullopt;
            return static_cast<int>(it->template get<double>());
        };
        const auto cmd = textOf(info, "cmd"), name = textOf(info, "pcName");
        if (name.empty() || cmd == "st") continue;   // 录卡不是掷骰
        auto who = std::find_if(characters.begin(), characters.end(),
                                [&](const Character& c) { return c.name == name; });
        if (who == characters.end()) { characters.push_back({name}); who = std::prev(characters.end()); }

        for (const auto& item : info["items"]) {
            if (!item.is_object()) continue;
            const auto rank = numberOf(item, "rank");
            if (!rank || *rank == 0) { ++who->rolls; continue; }
            const bool ok = *rank > 0;
            ok ? ++who->success : ++who->failure;
            if (*rank >= 4) ++who->critical;
            if (*rank <= -2) ++who->fumble;

            std::string skill = cmd == "sc" ? "理智" : textOf(item, "expr2");
            while (!skill.empty() && skill.back() >= '0' && skill.back() <= '9') skill.pop_back();
            skill = canonical(skill);
            if (!skill.empty()) {
                auto entry = std::find_if(who->skills.begin(), who->skills.end(),
                                          [&](const Skill& s) { return s.name == skill; });
                if (entry == who->skills.end()) { who->skills.push_back({skill}); entry = std::prev(who->skills.end()); }
                ok ? ++entry->success : ++entry->failure;
            }
            if (cmd == "sc") {
                if (const auto before = numberOf(item, "sanOld"); before && !who->sanBefore) who->sanBefore = before;
                if (const auto after = numberOf(item, "sanNew")) who->sanAfter = after;
            }
        }
    }
    std::erase_if(characters, [](const Character& c) { return c.checks() == 0 && c.rolls == 0; });
    return characters;
}

// 属性与不靠成长检定提升的数值，不列进成长检定指令。
inline bool canGrow(const std::string& skill) {
    static const std::unordered_set<std::string> fixed = {
        "力量", "体质", "体型", "敏捷", "外貌", "智力", "灵感", "意志", "教育", "知识",
        "幸运", "理智", "信用评级", "克苏鲁神话", "生命", "生命值", "魔法", "魔法值", "移动力", "体格"};
    return !fixed.count(skill);
}

}  // namespace dice::log_roll_stats
