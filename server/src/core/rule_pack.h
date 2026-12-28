#pragma once
// 规则包：一份 JSON 描述一套规则（属性、检定、指令、速查、车卡、文案）。
// 这里只负责解析、继承、合并与分享码，不接触消息和数据库。
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>
#include <nlohmann/json.hpp>

namespace dice::rule_pack {

using json = nlohmann::json;

/// 属性表里的一行。
struct Attribute {
    std::string name;
    std::vector<std::string> alias;
    std::string group;              // 人物卡上的分组名；空 = 按名称归到内置分组
    std::optional<int> value;       // 没有录入时的数值
    std::string formula;            // 没有录入时的算式（与 value 二选一）
    std::string maximum;            // 上限算式
    std::string create;             // .pc build 用的掷骰式
    std::string show;               // 人物卡上显示的内容（模板）
    bool hidden = false;            // 不在人物卡上列出
};

/// 检定的一个成功等级，从上往下取第一个成立的；when 为空表示其余情况。
struct Level {
    std::string when, name, text;
    std::string grade;              // critical / extreme / hard / success / failure / fumble，用于统计
};

struct Check {
    std::string dice, bonus, penalty;   // 普通、奖励（优势）、惩罚（劣势）掷骰式
    std::string total;                  // 结果算式；空 = 出目
    std::string target;                 // 没有给出难度时的难度
    std::string reply;                  // 回复模板；空 = 默认文案
    std::vector<std::string> commands;  // 除 .ra / .rc 之外的指令名
    std::vector<Level> levels;

    /// 没有自己的掷骰式和等级时，沿用 COC7 检定。
    bool custom() const { return !dice.empty() || !levels.empty(); }
    bool mentions(const std::vector<std::string>& names) const;
    bool usesTarget() const;
    bool usesModifier() const;
};

struct Command {
    std::string output;   // 旧写法：{表达式} 简易模板
    std::string script;   // DiceScript 模板
    std::string help;
};

struct NameCard { std::string name, text; };
struct CreateItem { std::string attribute, source; };

struct Rule {
    std::string name, fullName, version, author, description, tip;
    std::string mechanics;              // 内置机制（coc7r）
    std::map<std::string, bool> options;
    std::string script;                 // 函数定义，所有脚本共用
    std::vector<std::string> keys;
    int diceSides = 0;
    bool coc = true;                    // 使用内置的 COC7 默认值、公式和自动计算
    std::vector<Attribute> attributes;  // 按显示顺序
    std::unordered_map<std::string, std::string> alias;   // 小写名称 → 规范名
    std::map<std::string, int> defaults;
    std::map<std::string, std::string> derived, maxima;
    Check check;
    std::vector<NameCard> nameCards;
    std::map<std::string, Command> commands;
    std::map<std::string, std::string> commandAlias;
    std::vector<std::string> disabled;                    // 小写
    std::map<std::string, std::string> help, entries, texts;
    std::map<std::string, std::vector<std::string>> decks;
    std::map<std::string, std::vector<CreateItem>> create; // 小写模板名 → 车卡项目
    json source;                        // 合并后的 JSON，供导出

    const Attribute* attribute(const std::string& canonical) const;
    /// 在显示顺序中的位置；没有列出时返回属性数量。
    size_t order(const std::string& canonical) const;
    std::optional<std::string> canonical(const std::string& name) const;
};

/// 指令名不分大小写；这些指令不能被规则包改名、停用或占用。
bool protectedCommand(const std::string& name);

/// 把 @p over 叠加到 @p base：同名项目以 over 为准，值为 null 表示删除。
json merge(json base, const json& over);

/// 按 extends 展开继承。@p find 按规则名或切换关键字返回 JSON，找不到返回 nullptr。
/// 没有写 extends 时：自带检定的规则独立，其余沿用 COC7。
json resolve(const json& pack, const std::function<const json*(const std::string&)>& find);

/// @p canonical 是内置同义词的归一函数；规则没有列出的名称按它处理。
using Canonicalize = std::function<std::string(const std::string&)>;
Rule parse(const json& merged, const Canonicalize& canonical = {});

/// 编辑器和导入预览用的检查结果。code 由界面翻译。
struct Problem { std::string code, where; };
std::vector<Problem> validate(const json& pack);

/// 算式里是否出现了 @p names 之一（英文名称按整词比较）。
bool mentionsAny(const std::string& expression, const std::vector<std::string>& names);
std::string replaceName(std::string expression, const std::string& name, const std::string& value);

/// 名称是否像一份规则（含任意可用字段）。
bool looksLikePack(const json& value);

// ─── 分享码 ───────────────────────────────────────────────────
inline constexpr const char* kSharePrefix = "DNRULE1.";
inline constexpr size_t kMaxPackBytes = 1024 * 1024;
std::string encodeShare(const json& pack);
/// 从任意文字中取出第一段分享码并还原；不是分享码或内容损坏时返回空。
std::optional<json> decodeShare(const std::string& text);

/// 新建规则时的起始内容。@p label 翻译等级名称（critical / success …）。
json starter(const std::string& kind, const std::function<std::string(const std::string&)>& label);
const std::vector<std::string>& starterKinds();

}  // namespace dice::rule_pack
