#pragma once

#include "presentation_style.h"

#include <algorithm>
#include <initializer_list>
#include <map>
#include <set>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dice::card_sheet {

// Human-readable character sheets. Numeric tokens stay `name:value` so one
// line can still be copied into `.st`. Each group is a title plus one line;
// the chat window wraps that line, because a fixed column count breaks
// differently on every window width.

enum class Kind { kAbility, kVital, kSkill, kCoin, kFormula, kOther };
enum class Mode { kFull, kDelta };

struct Item {
    std::string name;
    Kind kind = Kind::kSkill;
    std::optional<int> value;
    std::optional<int> before;
    std::optional<int> maximum;
    std::optional<int> beforeMaximum;
    int shield = 0;
    std::string literal;
    bool derived = false;
    size_t index = 0;
    std::optional<std::string> fieldValue; // Named nonnumeric field (formula or typed attribute).
    std::string group;   // 规则指定的分组名；空 = 按 kind 分组
    int order = -1;      // 规则属性表里的位置
};

struct Labels {
    std::string abilities;
    std::string vitals;
    std::string skills;
    std::string coins;
    std::string formulas;
    std::string other;
    std::string derived;
};

struct Options {
    Mode mode = Mode::kFull;
    bool bars = false;
    std::string tableValueHeading;
};

template <typename Translate>
inline Labels translatedLabels(Translate tr) {
    return {tr("card.sheet.abilities"), tr("card.sheet.vitals"), tr("card.sheet.skills"),
            tr("card.sheet.coins"), tr("card.sheet.formulas"), tr("card.sheet.other"), tr("card.sheet.derived")};
}

inline Kind classify(const std::string& name) {
    static const std::map<std::string, Kind> kinds = [] {
        std::map<std::string, Kind> out;
        for (const char* ability : {"力量", "体质", "体型", "敏捷", "外貌", "智力", "意志", "教育", "感知", "魅力"})
            out.emplace(ability, Kind::kAbility);
        for (const char* vital : {"生命值", "临时生命值", "理智", "魔法值", "幸运", "体格", "移动",
                                  "护甲等级", "速度", "先攻", "熟练加值", "等级", "BUILD", "MOV"})
            out.emplace(vital, Kind::kVital);
        for (const char* coin : {"铂金币", "金币", "银金币", "银币", "铜币"})
            out.emplace(coin, Kind::kCoin);
        return out;
    }();
    const auto it = kinds.find(name);
    return it == kinds.end() ? Kind::kSkill : it->second;
}

inline int rankIn(const std::string& name, std::initializer_list<const char*> order) {
    int index = 0;
    for (const char* item : order) {
        if (name == item) return index;
        ++index;
    }
    return 1000;
}

inline std::string numberText(int value, std::optional<int> maximum, int shield) {
    std::string text = std::to_string(value);
    if (maximum) text += "/" + std::to_string(*maximum);
    else if (shield > 0) text += "(+临时" + std::to_string(shield) + ")";
    return text;
}

inline const char* barLabel(const std::string& name) {
    if (name == "生命值") return "HP";
    if (name == "理智") return "SAN";
    if (name == "魔法值") return "MP";
    return nullptr;
}

inline std::string cellText(const Item& item, const Options& options) {
    if (item.fieldValue) return item.name + "=" + *item.fieldValue;
    if (!item.literal.empty()) return item.literal;
    if (!item.value) return {};
    const bool bar = options.bars && options.mode == Mode::kFull && item.maximum && *item.maximum > 0
        && item.kind == Kind::kVital && barLabel(item.name) != nullptr && !item.before;
    if (bar) {
        return std::string("[[bar:") + barLabel(item.name) + "|" + std::to_string(*item.value)
            + "|" + std::to_string(*item.maximum) + "]]";
    }
    const std::string current = numberText(*item.value, item.maximum, item.shield);
    if (!item.before) return item.name + ":" + current;
    const std::optional<int> beforeMaximum = item.beforeMaximum ? item.beforeMaximum : item.maximum;
    const std::string previous = numberText(*item.before, beforeMaximum, 0);
    if (previous == current) return item.name + ":" + current;
    return item.name + ":" + previous + " → " + current;
}

inline void appendCells(std::string& out, const std::vector<std::string>& cells) {
    for (size_t i = 0; i < cells.size(); ++i) {
        if (i) out += ' ';
        out += cells[i];
    }
}

// Cell contents can come from a player's card. Keep them on one line and
// literal, including pipes, component markers and Markdown/HTML punctuation.
inline std::string tableLiteral(const std::string& value) {
    std::string text;
    for (char ch : value) {
        if (ch == '\r' || ch == '\n') { text += ' '; continue; }
        if (std::string_view(R"(\|`*_{}[]()<>!#~$&)").find(ch) != std::string_view::npos) text += '\\';
        text += ch;
    }
    return text;
}

inline std::string formatSheet(std::vector<Item> items, const Labels& labels, const Options& options) {
    for (size_t i = 0; i < items.size(); ++i) items[i].index = i;
    std::vector<const Item*> main;
    std::vector<const Item*> derived;
    bool cocShape = false;
    bool dndShape = false;
    for (const auto& item : items) {
        if (item.derived) { derived.push_back(&item); continue; }
        main.push_back(&item);
        if (item.kind == Kind::kAbility && (item.name == "体型" || item.name == "外貌" || item.name == "意志" || item.name == "教育"))
            cocShape = true;
        if ((item.kind == Kind::kAbility && (item.name == "感知" || item.name == "魅力")) || item.kind == Kind::kCoin) dndShape = true;
    }
    const bool dndOrder = dndShape && !cocShape;

    std::map<Kind, int> counts;
    for (const Item* item : main) ++counts[item->kind];
    int groups = 0;
    bool big = false;
    for (const auto& [unused, count] : counts) {
        (void)unused;
        if (count > 0) ++groups;
        if (count >= 4) big = true;
    }
    const bool headers = options.mode == Mode::kFull || groups >= 2 || big;
    auto byIndex = [](const Item* a, const Item* b) { return a->index < b->index; };
    auto sortMain = [&](std::vector<const Item*>& group, Kind kind) {
        if (kind == Kind::kFormula || kind == Kind::kOther) {
            std::stable_sort(group.begin(), group.end(), byIndex);
            return;
        }
        std::stable_sort(group.begin(), group.end(), [&](const Item* a, const Item* b) {
            if (kind == Kind::kAbility) {
                const int ra = rankIn(a->name, dndOrder
                    ? std::initializer_list<const char*>{"力量", "敏捷", "体质", "智力", "感知", "魅力"}
                    : std::initializer_list<const char*>{"力量", "体质", "体型", "敏捷", "外貌", "智力", "意志", "教育", "感知", "魅力"});
                const int rb = rankIn(b->name, dndOrder
                    ? std::initializer_list<const char*>{"力量", "敏捷", "体质", "智力", "感知", "魅力"}
                    : std::initializer_list<const char*>{"力量", "体质", "体型", "敏捷", "外貌", "智力", "意志", "教育", "感知", "魅力"});
                if (ra != rb) return ra < rb;
            } else if (kind == Kind::kVital) {
                const auto order = {"生命值", "临时生命值", "理智", "魔法值", "幸运", "体格", "移动",
                                    "护甲等级", "速度", "先攻", "熟练加值", "等级", "BUILD", "MOV"};
                const int ra = rankIn(a->name, order);
                const int rb = rankIn(b->name, order);
                if (ra != rb) return ra < rb;
            } else if (kind == Kind::kCoin) {
                const auto order = {"铂金币", "金币", "银金币", "银币", "铜币"};
                const int ra = rankIn(a->name, order);
                const int rb = rankIn(b->name, order);
                if (ra != rb) return ra < rb;
            } else if (kind == Kind::kSkill) {
                if (a->value != b->value) {
                    if (!a->value) return false;
                    if (!b->value) return true;
                    if (*a->value != *b->value) return *a->value > *b->value;
                }
            }
            if (a->name != b->name) return a->name < b->name;
            return a->index < b->index;
        });
    };

    // 规则属性表里的项目按表中的顺序排列，排在其余项目前面。
    const auto byRule = [](const Item* a, const Item* b) {
        return a->order >= 0 && (b->order < 0 || a->order < b->order);
    };
    const std::pair<Kind, const std::string*> sections[] = {
        {Kind::kAbility, &labels.abilities},
        {Kind::kVital, &labels.vitals},
        {Kind::kSkill, &labels.skills},
        {Kind::kCoin, &labels.coins},
        {Kind::kFormula, &labels.formulas},
        {Kind::kOther, &labels.other},
    };
    std::string out;
    auto writeSection = [&](const std::string& label, std::vector<const Item*> group, bool showLabel) {
        if (!options.tableValueHeading.empty() && !group.empty()) {
            std::string rows;
            for (const Item* item : group) {
                std::string name = item->name, value;
                if (item->fieldValue) {
                    value = tableLiteral(*item->fieldValue);
                } else if (!item->literal.empty()) {
                    name = item->literal;
                } else if (item->value) {
                    if (options.bars && item->kind == Kind::kVital && barLabel(name)
                        && item->maximum && *item->maximum > 0)
                        value = presentation::statusBar(barLabel(name), *item->value, *item->maximum,
                            PresentationStyle::kVisual, ContentFormat::kMarkdown);
                    else value = numberText(*item->value, item->maximum, item->shield);
                } else continue;
                rows += "| " + tableLiteral(name) + " | " + value + " |\n";
            }
            if (!rows.empty()) {
                if (!out.empty()) out += "\n\n";
                out += "| " + tableLiteral(label) + " | " + tableLiteral(options.tableValueHeading)
                    + " |\n| --- | --- |\n" + rows.substr(0, rows.size() - 1);
            }
            return;
        }
        std::vector<std::string> cells;
        for (const Item* item : group) {
            std::string text = cellText(*item, options);
            if (!text.empty()) cells.push_back(std::move(text));
        }
        if (cells.empty()) return;
        if (!out.empty()) out += '\n';
        if (showLabel && !label.empty()) out += label + '\n';
        appendCells(out, cells);
    };
    // 规则的分组与内置分组同名时合并成一组。
    for (const auto& [kind, label] : sections)
        if (std::any_of(items.begin(), items.end(), [&](const Item& item) { return !item.group.empty() && item.group == *label; }))
            for (auto& item : items) if (item.group.empty() && item.kind == kind) item.group = *label;
    std::vector<const Item*> grouped;
    for (const Item* item : main) if (!item->group.empty()) grouped.push_back(item);
    std::stable_sort(grouped.begin(), grouped.end(), byRule);
    for (std::set<std::string> written; const Item* first : grouped) {
        if (!written.insert(first->group).second) continue;
        std::vector<const Item*> group;
        for (const Item* item : grouped) if (item->group == first->group) group.push_back(item);
        writeSection(first->group, std::move(group), true);
    }
    for (const auto& [kind, label] : sections) {
        std::vector<const Item*> group;
        for (const Item* item : main) if (item->kind == kind && item->group.empty()) group.push_back(item);
        sortMain(group, kind);
        std::stable_sort(group.begin(), group.end(), byRule);
        writeSection(*label, std::move(group), headers);
    }
    std::stable_sort(derived.begin(), derived.end(), byIndex);
    writeSection(labels.derived, std::move(derived), true);
    return out;
}

} // namespace dice::card_sheet
