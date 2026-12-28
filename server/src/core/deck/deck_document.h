#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <vector>

namespace dice::deck_files {

/// 牌堆文件支持的扩展名：.json .jsonc .yaml .yml .toml。
bool isDeckFilename(std::string_view name);
/// 转换后的文件名：扩展名换成 .json。
std::string jsonFilename(const std::string& name);

/// 把牌堆文件内容转换成「名称 → 牌面列表」的 JSON 对象，文件信息放在 _title、_author、_version、
/// _date、_brief，只有部分牌堆可以直接抽取时用 _export 列出。支持 Dice! JSON（允许注释与多余的
/// 逗号）、SinaNya YAML 和海豹 TOML。格式错误或其中没有牌堆时抛出 std::runtime_error。
nlohmann::json parseDeck(std::string_view filename, const std::string& text);

struct DeckFileInfo {
    std::string title, author, version, date, brief;
};
DeckFileInfo deckInfo(const nlohmann::json& document);
/// 文件指定了要列出的牌堆（_export、_exports、_keys）时返回这些名字。
std::vector<std::string> listedDecks(const nlohmann::json& document);

}  // namespace dice::deck_files
