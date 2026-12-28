#pragma once

// SealDice → DiceNext importer. The source is a SealDice `data` directory or a
// backup zip made by it; the source itself is never written to. The result has
// the same shape as the old-Dice! importer, so both share one API and one page.
#include "../core/deck/card_deck.h"
#include "legacy_import_v2.h"
#include "seal_text_defaults.h"
#include "../core/deck/deck_document.h"
#include "../core/rule_pack.h"
#include "../core/seal_rule_template.h"
#include "../message/log_images.h"
#include "../service/backup_archive.h"
#include "command_shortcut_store.h"
#include "../../third_party/tomlplusplus/toml.hpp"

#include <sqlite3.h>
#include <yaml-cpp/yaml.h>
#include <atomic>
#include <cmath>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <regex>
#include <set>
#include <string>
#include <vector>

namespace dice::sealimport {
namespace fs = std::filesystem;
namespace res = dice::migration_resources;
using json = nlohmann::json;
using legacyv2::ImportOptions;
using legacyv2::ImportResult;
using legacyv2::legacyResourceDetail;
using legacyv2::readFile;
using legacyv2::reply_import_safety::trim;

inline std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

/// 插件存储（data/plugins.db）由运行中的插件管理器持有，写入要经过它。
struct Hooks {
    std::function<std::optional<std::string>(const std::string&)> kvGet;
    std::function<void(const std::string&, const std::string&)> kvSet;
    std::string pluginDir = "data/plugins/js";   // 插件管理正在使用的目录
};

// ─── 来源目录 ────────────────────────────────────────────────

inline bool instanceDirectory(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path / "serve.yaml", ec) || fs::is_regular_file(path / "data.db", ec);
}
/// data 目录里的骰子实例，通常是 data/default。
inline fs::path instanceIn(const fs::path& data) {
    std::error_code ec;
    if (instanceDirectory(data / "default")) return data / "default";
    for (fs::directory_iterator it(data, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryError;
        if (it->is_directory(entryError) && instanceDirectory(it->path())) return it->path();
    }
    return {};
}
/// 接受海豹的程序目录、data 目录或 data/default 目录，返回实例目录；不是海豹数据时返回空。
inline fs::path locate(const fs::path& path) {
    std::error_code ec;
    if (!fs::is_directory(path, ec)) return {};
    if (instanceDirectory(path)) return path;
    if (auto found = instanceIn(path / "data"); !found.empty()) return found;
    return instanceIn(path);
}
inline bool archiveFile(const fs::path& path) {
    std::error_code ec;
    return fs::is_regular_file(path, ec) && res::lowerExtension(path) == ".zip";
}
/// 供 API 分辨来源：旧版 Dice! 目录不含 serve.yaml 与 data.db。
inline bool recognizes(const fs::path& path) {
    if (!archiveFile(path)) return !locate(path).empty();
    const auto listed = backup::zipList(path);
    return listed.exitCode == 0 && (listed.output.find("/serve.yaml") != std::string::npos
        || listed.output.find("/data.db") != std::string::npos);
}

class Source {
public:
    explicit Source(const fs::path& path) {
        static std::atomic<unsigned> serial{0};
        temp_ = fs::path("data") / ("seal-import-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count())
            + "-" + std::to_string(++serial));
        fs::path root = path;
        if (archiveFile(path)) {
            const auto extracted = backup::zipExtract(path, temp_ / "source");
            if (extracted.exitCode != 0) { error = "无法解压海豹备份：" + extracted.output; return; }
            root = temp_ / "source";
        }
        dice = locate(root);
        if (dice.empty()) { error = "所选位置没有可识别的海豹数据；请选择海豹的 data 目录或它生成的备份压缩包"; return; }
        if (res::isLink(dice)) { error = "海豹数据目录是链接，未导入"; return; }
        data = dice.parent_path();
    }
    ~Source() { std::error_code ec; if (!temp_.empty()) fs::remove_all(temp_, ec); }
    Source(const Source&) = delete;
    Source& operator=(const Source&) = delete;

    /// 海豹可能还在运行：连同 WAL 复制出来再读，不碰原来的资料库。
    fs::path database(const char* name) {
        const auto file = dice / name;
        std::error_code ec;
        if (!fs::is_regular_file(file, ec)) return {};
        if (!res::safePath(dice, file)) throw std::runtime_error(std::string(name) + " 是链接或超出所选目录");
        const auto target = temp_ / "db" / name;
        fs::create_directories(target.parent_path());
        fs::copy_file(file, target, fs::copy_options::overwrite_existing);
        const auto wal = fs::path(file) += "-wal";
        if (fs::is_regular_file(wal, ec)) fs::copy_file(wal, fs::path(target) += "-wal", fs::copy_options::overwrite_existing);
        return target;
    }
    fs::path scratch(const std::string& name) const { return temp_ / name; }

    fs::path data, dice;
    std::string error;
private:
    fs::path temp_;
};

// ─── 读取工具 ────────────────────────────────────────────────

/// 只读访问复制出来的资料库；旧版本缺少的列按空值读。
class Table {
public:
    struct Row {
        sqlite3_stmt* st;
        std::string text(int i) const {
            const auto* p = static_cast<const char*>(sqlite3_column_blob(st, i));
            return p ? std::string(p, static_cast<size_t>(sqlite3_column_bytes(st, i))) : std::string();
        }
        long long integer(int i) const { return sqlite3_column_int64(st, i); }
        bool null(int i) const { return sqlite3_column_type(st, i) == SQLITE_NULL; }
    };
    explicit Table(const fs::path& file) {
        if (sqlite3_open_v2(res::utf8(file).c_str(), &db_, SQLITE_OPEN_READWRITE, nullptr) != SQLITE_OK) {
            const std::string message = db_ ? sqlite3_errmsg(db_) : "open failed";
            sqlite3_close(db_); db_ = nullptr;
            throw std::runtime_error("无法打开海豹资料库 " + res::utf8(file.filename()) + "：" + message);
        }
    }
    ~Table() { sqlite3_close(db_); }
    Table(const Table&) = delete;
    Table& operator=(const Table&) = delete;

    std::set<std::string> columns(const std::string& table) const {
        std::set<std::string> out;
        run("PRAGMA table_info(" + table + ")", [&](const Row& row) { out.insert(row.text(1)); });
        return out;
    }
    template<class Each>
    void each(const std::string& table, const std::vector<std::string>& names, Each&& each, const std::string& tail = {}) const {
        const auto known = columns(table);
        if (known.empty()) return;
        std::string sql = "SELECT ";
        for (size_t i = 0; i < names.size(); ++i) sql += (i ? "," : "") + (known.count(names[i]) ? names[i] : std::string("NULL"));
        run(sql + " FROM " + table + (tail.empty() ? "" : " " + tail), std::forward<Each>(each));
    }
private:
    template<class Each> void run(const std::string& sql, Each&& each) const {
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db_, sql.c_str(), -1, &st, nullptr) != SQLITE_OK)
            throw std::runtime_error(std::string("读取海豹资料库失败：") + sqlite3_errmsg(db_));
        const std::unique_ptr<sqlite3_stmt, int (*)(sqlite3_stmt*)> guard(st, sqlite3_finalize);
        int code;
        while ((code = sqlite3_step(st)) == SQLITE_ROW) each(Row{st});
        if (code != SQLITE_DONE) throw std::runtime_error(std::string("读取海豹资料库失败：") + sqlite3_errmsg(db_));
    }
    sqlite3* db_ = nullptr;
};

inline json parseObject(const std::string& text) {
    auto value = json::parse(text, nullptr, false);
    return value.is_object() ? value : json::object();
}

/// DiceScript 的值：{"t":类型,"v":内容}。
struct Value {
    enum Type { Int = 0, Float = 1, String = 2, Null = 4, Computed = 5, Array = 6, Dict = 7 };
    int type = -1;
    json v;

    static Value of(const json& raw) {
        if (!raw.is_object() || !raw.contains("t") || !raw["t"].is_number_integer()) return {};
        return {raw["t"].get<int>(), raw.contains("v") ? raw["v"] : json()};
    }
    std::optional<long long> integer() const {
        if (type == Int && v.is_number_integer()) return v.get<long long>();
        if (type == Float && v.is_number() && std::floor(v.get<double>()) == v.get<double>() && std::fabs(v.get<double>()) < 1e15)
            return static_cast<long long>(v.get<double>());
        return std::nullopt;
    }
    json items() const { return v.is_object() && v.contains("list") && v["list"].is_array() ? v["list"] : json::array(); }
    json fields() const { return v.is_object() && v.contains("dict") && v["dict"].is_object() ? v["dict"] : json::object(); }
    std::string expression() const { return type == Computed && v.is_object() ? v.value("expr", std::string()) : std::string(); }
    std::string text() const {
        if (const auto number = integer()) return std::to_string(*number);
        if (type == Float && v.is_number()) return v.dump();
        if (type == String && v.is_string()) return v.get<std::string>();
        return expression();
    }
};
/// attrs.data 里的全部变量。
inline json attributes(const std::string& blob) {
    const auto raw = json::parse(blob, nullptr, false);
    return Value::of(raw).type == Value::Dict ? Value::of(raw).fields() : json::object();
}

/// 相同原因的条目合成一条，列出前几个名字与总数。
class Notes {
public:
    void add(const std::string& reason, const std::string& name, const std::string& status = "preserved") {
        auto& entry = entries_[{status, reason}];
        if (++entry.first <= 5) entry.second += (entry.second.empty() ? "" : "、") + name;
    }
    void flush(ImportResult& result) {
        for (const auto& [key, entry] : entries_)
            legacyResourceDetail(result, entry.first > 5 ? entry.second + " 等 " + std::to_string(entry.first) + " 项" : entry.second,
                                 key.first, key.second);
        entries_.clear();
    }
private:
    std::map<std::pair<std::string, std::string>, std::pair<int, std::string>> entries_;
};

// ─── 账号标识 ────────────────────────────────────────────────

struct Address {
    std::string platform, id;
    bool group = false;
    explicit operator bool() const { return !id.empty(); }
};
inline bool qqPlatform(const std::string& platform) { return platform == "onebot_v11" || platform == "milky"; }

/// 海豹的统一标识（QQ:123、QQ-Group:456、DISCORD-CH-Group:…）→ DiceNext 的平台与账号。
/// 界面测试窗口和 DiceNext 没有对应适配器的平台返回空。
inline Address address(const std::string& unified, const ImportOptions& opts) {
    static const std::vector<std::tuple<const char*, const char*, bool, bool>> prefixes{
        {"QQ-Group:", "qq", true, false}, {"QQ:", "qq", false, false},
        {"OpenQQ-Group:", "qq_official", true, true}, {"OpenQQ:", "qq_official", false, true},
        {"DISCORD-CH-Group:", "discord", true, false}, {"DISCORD:", "discord", false, false},
        {"KOOK-CH-Group:", "kook", true, false}, {"KOOK:", "kook", false, false}};
    for (const auto& [prefix, platform, group, scoped] : prefixes) {
        if (unified.rfind(prefix, 0) != 0) continue;
        std::string id = unified.substr(std::char_traits<char>::length(prefix));
        // 官方机器人的标识前面带机器人自己的账号。
        if (scoped) { const auto dash = id.find('-'); if (dash == std::string::npos) return {}; id.erase(0, dash + 1); }
        if (id.empty() || id.find_first_of(":\x1f") != std::string::npos) return {};
        const std::string name = platform;
        return {name == "qq" ? (qqPlatform(opts.targetPlatform) ? opts.targetPlatform : std::string("onebot_v11")) : name, id, group};
    }
    return {};
}
/// 群内人物卡的编号「群标识-用户标识」。
inline std::pair<std::string, std::string> splitMember(const std::string& id) {
    static const std::vector<std::pair<std::string, std::string>> kinds{
        {"QQ-Group:", "QQ:"}, {"OpenQQ-Group:", "OpenQQ:"}, {"DISCORD-CH-Group:", "DISCORD:"}, {"KOOK-CH-Group:", "KOOK:"},
        {"PG-QQ:", "QQ:"}, {"PG-OpenQQ:", "OpenQQ:"}, {"PG-DISCORD:", "DISCORD:"}, {"PG-KOOK:", "KOOK:"}};
    for (const auto& [group, user] : kinds) {
        if (id.rfind(group, 0) != 0) continue;
        const auto at = id.find("-" + user, group.size());
        if (at != std::string::npos) return {id.substr(0, at), id.substr(at + 1)};
    }
    return {};
}
/// 界面测试窗口的数据不属于任何真实的群或用户。
inline bool interfaceTest(const std::string& id) { return id.rfind("UI", 0) == 0 || id.rfind("PG-UI", 0) == 0; }
/// 群设置写到所选账号；来自其他平台的群写到该平台的公共设置。
inline ImportOptions optionsFor(const Address& target, ImportOptions opts) {
    if (target.platform != opts.targetPlatform) { opts.targetPlatform = target.platform; opts.targetAdapterId.clear(); }
    return opts;
}

// ─── 人物卡与变量 ────────────────────────────────────────────

struct Player { std::string name, nameTemplate; long long side = 0, lastCommand = 0; };
struct Group { std::string log; bool logOn = false, bound = false; std::vector<std::string> initiative; };
/// 前面阶段读到、后面阶段要用的内容。
struct Context {
    Database& db;
    ConfigManager& cfg;
    ImportOptions opts;
    Hooks hooks;
    std::map<std::string, Group> groups;                            // 海豹群标识
    std::map<std::pair<std::string, std::string>, Player> players;  // 群标识、用户标识
    std::set<std::string> plugins;                                  // 已迁入的插件
    json texts = json::object();                                    // 改过的文案（分组:键 → 变体）
};

inline bool putUserSetting(Context& ctx, const std::string& user, const std::string& group, const std::string& key,
                           const std::string& value) {
    auto* st = ctx.db.getStorage();
    if (!st) throw std::runtime_error("用户设置数据库不可用");
    const auto rows = st->get_all<UserSettingRow>(orm::where(orm::c(&UserSettingRow::userId) == user
        and orm::c(&UserSettingRow::groupId) == group and orm::c(&UserSettingRow::key) == key));
    if (!rows.empty() && !ctx.opts.overwriteData) return rows.front().value == value;
    legacyv2::upsertUserSetting(ctx.db, user, group, key, value);
    return true;
}
inline bool putVariable(Context& ctx, const std::string& key, const std::string& value) {
    if (!ctx.hooks.kvSet) return false;
    if (ctx.hooks.kvGet && !ctx.opts.overwriteData)
        if (const auto current = ctx.hooks.kvGet(key)) return *current == value;
    ctx.hooks.kvSet(key, value);
    return true;
}

struct Sheet {
    json attrs = json::object();
    std::vector<std::pair<std::string, std::string>> settings;   // 跟着「用户 + 群」走的调整值
    bool empty() const { return attrs.empty() && settings.empty(); }
};

/// 技能名后的熟练倍率：1 倍写成「运动*」，其余写成「运动*0.5」。
inline std::string proficiencyMark(const Value& factor) {
    if (const auto whole = factor.integer(); whole && *whole == 1) return "*";
    return "*" + factor.text();
}

inline Sheet convertSheet(const json& dict, const std::string& label, Notes& notes) {
    Sheet sheet;
    json texts = json::object(), expressions = json::object();
    auto put = [&](const std::string& name, long long value) {
        const auto key = CharacterCardStore::canonical(name);
        if (sheet.attrs.contains(key) && key != name) { notes.add("同义属性重复，保留标准名称的数值", label + "/" + name); return; }
        sheet.attrs[key] = value;
    };
    for (const auto& [name, raw] : dict.items()) {
        const auto value = Value::of(raw);
        const auto number = value.integer();
        if (name.rfind("$法术位上限_", 0) == 0) { if (number) put("ssmax" + name.substr(std::string("$法术位上限_").size()), *number); continue; }
        if (name.rfind("$法术位_", 0) == 0) { if (number) put("ss" + name.substr(std::string("$法术位_").size()), *number); continue; }
        if (name == "DSS" || name == "DSF") { if (number && *number) put(name == "DSS" ? "dssuccess" : "dsfail", *number); continue; }
        if (name == "$buff_hp") { if (number && *number) put("临时生命值", *number); continue; }
        if (name.rfind("$buff_", 0) == 0) {
            if (number && *number) sheet.settings.emplace_back("buff:" + CharacterCardStore::canonical(name.substr(6)), std::to_string(*number));
            continue;
        }
        if (name.rfind("$stp_", 0) == 0) {   // 豁免熟练
            if (value.type == Value::Int || value.type == Value::Float) if (value.text() != "0") put(name.substr(5) + "豁免" + proficiencyMark(value), 0);
            continue;
        }
        if (name.empty() || name.front() == '$') continue;   // 模板版本、规则名等海豹内部字段
        if (number) { put(name, *number); continue; }
        switch (value.type) {
            case Value::Float: case Value::String: if (!value.text().empty()) texts[name] = value.text(); break;
            case Value::Computed: {
                const auto expression = value.expression();
                if (expression.rfind("pbCalc(", 0) == 0) {   // DND 技能：加值 + 熟练倍率
                    const auto parts = value.v.value("attrs", json::object());
                    const auto base = Value::of(parts.value("base", json())), factor = Value::of(parts.value("factor", json()));
                    const auto bonus = base.integer().value_or(0);
                    if (factor.text() != "0" && !factor.text().empty()) put(name + proficiencyMark(factor), bonus);
                    else if (bonus) put(name + "*0", bonus);
                    break;
                }
                expressions[name] = expression;
                if (expression.find_first_of("?;{") != std::string::npos || expression.find("this.") != std::string::npos)
                    notes.add("算式使用了 DiceNext 人物卡不支持的 DiceScript 语法，已按原文保存，请检查", label + "/" + name);
                break;
            }
            case Value::Null: break;
            default: notes.add("列表、字典或函数类型的属性没有对应的格式，未导入", label + "/" + name);
        }
    }
    json meta = json::object();
    if (!texts.empty()) meta["texts"] = std::move(texts);
    if (!expressions.empty()) { meta["expressions"] = expressions; meta["legacyExpressions"] = std::move(expressions); }
    if (!meta.empty()) sheet.attrs["__meta"] = std::move(meta);
    return sheet;
}

struct CardCounts { int cards = 0, users = 0, variables = 0, shortcuts = 0; };

/// 海豹里没有绑卡的群各有一份数据，DiceNext 的无名卡则由所有群共用；
/// 因此每份群内数据成为一张有名字的卡，并绑定到原来的群。
inline CardCounts importCards(Context& ctx, const Table& db, ImportResult& result) {
    auto* store = ctx.db.getCardStorage();
    auto* settings = ctx.db.getStorage();
    if (!store || !settings) throw std::runtime_error("人物卡数据库不可用");
    CardCounts counts;
    Notes notes;
    struct Card { std::string sealId, user, name; Sheet sheet; std::vector<std::string> groups; };
    std::vector<Card> cards;
    std::map<std::string, size_t> bySheet;
    std::map<std::string, std::set<std::string>> names;             // 用户 → 已用的卡名
    std::vector<std::pair<std::string, std::string>> members;       // 群内数据：编号、绑定的卡
    std::map<std::string, std::string> memberData;

    db.each("attrs", {"id", "attrs_type", "name", "owner_id", "data", "binding_sheet_id"}, [&](const Table::Row& row) {
        const auto id = row.text(0);
        auto type = row.text(1);
        const auto pair = splitMember(id);
        if (type.empty() || type == "NULL") type = pair.second.empty() ? "" : "group_user";
        if (type == "character") {
            const auto owner = address(row.text(3), ctx.opts);
            const auto name = row.text(2).empty() ? std::string("人物卡") : row.text(2);
            if (!owner) { if (!interfaceTest(row.text(3))) notes.add("来自 DiceNext 不支持的平台，未导入", "人物卡：" + name); return; }
            Card card{id, owner.id, name, convertSheet(attributes(row.text(4)), name, notes), {}};
            for (int n = 2; !names[card.user].insert(card.name).second; ++n) card.name = name + "（" + std::to_string(n) + "）";
            bySheet[id] = cards.size();
            cards.push_back(std::move(card));
        } else if (type == "group_user" && !pair.second.empty() && !interfaceTest(pair.first)) {
            members.emplace_back(id, row.text(5)); memberData[id] = row.text(4);
        }
    });
    for (const auto& [id, binding] : members) {
        const auto [groupId, userId] = splitMember(id);
        const bool privateChat = groupId.rfind("PG-", 0) == 0;
        const auto user = address(userId, ctx.opts), group = privateChat ? Address{} : address(groupId, ctx.opts);
        if (!user || (!group && !privateChat)) { notes.add("来自 DiceNext 不支持的平台，未导入", id); continue; }
        const auto linked = bySheet.find(binding);
        const bool bound = !binding.empty() && linked != bySheet.end();
        if (bound) {
            if (cards[linked->second].user == user.id) cards[linked->second].groups.push_back(group.id);
            else notes.add("绑定的人物卡属于另一个用户，未绑定", id);
        }
        const auto player = ctx.players.find({groupId, userId});
        std::string name = player == ctx.players.end() ? std::string() : player->second.name;
        if (name.empty()) name = privateChat ? std::string("私聊") : "群" + group.id;
        Card card{id, user.id, name, convertSheet(attributes(memberData[id]), name, notes), {}};
        if (card.sheet.empty()) continue;
        // 改绑其他卡后，海豹仍留着群内的旧数据；与已有的卡相同就不必再建一张。
        if (bound && std::any_of(cards.begin(), cards.end(), [&](const Card& other) { return other.user == card.user && other.sheet.attrs == card.sheet.attrs; })) continue;
        if (names[user.id].count(name)) card.name = name + "（" + (privateChat ? std::string("私聊") : group.id) + "）";
        for (int n = 2; !names[user.id].insert(card.name).second; ++n) card.name = name + "（" + std::to_string(n) + "）";
        if (!bound) card.groups.push_back(group.id);
        cards.push_back(std::move(card));
    }

    std::set<std::string> owners;
    std::vector<std::tuple<std::string, std::string, std::string, std::string>> writes;
    store->transaction([&] {
        for (auto& card : cards) {
            if (card.name.size() > 200) card.name = legacyv2::utf8Truncate(card.name, 200);
            auto attrs = card.sheet.attrs;
            attrs["__meta"]["sealId"] = card.sealId;   // 重复导入时认得出改过名的卡
            auto rows = store->get_all<CharacterCardRow>(orm::where(orm::c(&CharacterCardRow::userId) == card.user));
            const CharacterCardRow *same = nullptr, *named = nullptr;
            for (const auto& row : rows) {
                const auto saved = json::parse(row.attrs, nullptr, false);
                if (saved.is_object() && saved.contains("__meta") && saved["__meta"].is_object()
                    && saved["__meta"].value("sealId", std::string()) == card.sealId) same = &row;
                if (row.name == card.name) named = &row;
            }
            if (!same && named && !ctx.opts.overwriteData) {
                notes.add("已有同名人物卡，保留现有内容", card.user + "/" + card.name, "skipped"); continue;
            }
            if (const auto* target = same ? same : named) {
                card.name = target->name;
                if (json::parse(target->attrs, nullptr, false) != attrs) {
                    if (!ctx.opts.overwriteData) notes.add("迁入后有过改动，保留现有内容", card.user + "/" + card.name, "skipped");
                    else { auto row = *target; row.attrs = attrs.dump(); row.updatedAt = utils::nowIso8601(); store->update(row); ++counts.cards; }
                } else ++counts.cards;
            } else {
                CharacterCardRow row;
                row.userId = card.user; row.name = card.name; row.attrs = attrs.dump(); row.updatedAt = utils::nowIso8601();
                store->insert(row); ++counts.cards;
            }
            owners.insert(card.user);
            for (const auto& group : card.groups) {
                writes.emplace_back(card.user, group, "cardBind", card.name);
                for (const auto& [key, value] : card.sheet.settings) writes.emplace_back(card.user, group, key, value);
            }
        }
        return true;
    });
    settings->transaction([&] {
        for (const auto& [user, group, key, value] : writes)
            if (!putUserSetting(ctx, user, group, key, value)) notes.add("保留现有的绑卡或调整值", user + "/" + group, "skipped");
        return true;
    });
    counts.users = static_cast<int>(owners.size());
    notes.flush(result);
    return counts;
}

/// $m / $g 变量、快捷指令与先攻列表。
inline void importVariables(Context& ctx, const Table& db, CardCounts& counts, ImportResult& result) {
    Notes notes;
    std::vector<std::string> prefixes;
    if (const auto saved = ctx.cfg.get<json>("dice/command_prefixes", json()); saved.is_array())
        for (const auto& item : saved) if (item.is_string() && !item.get<std::string>().empty()) prefixes.push_back(item.get<std::string>());
    if (prefixes.empty()) prefixes = {".", "。", "!", "！", "/"};
    db.each("attrs", {"id", "attrs_type", "data"}, [&](const Table::Row& row) {
        const auto id = row.text(0);
        if (interfaceTest(id) || !splitMember(id).second.empty()) return;
        const auto target = address(id, ctx.opts);
        if (!target) return;
        const auto dict = attributes(row.text(2));
        const std::string mark = target.group ? "$g" : "$m";
        const auto scoped = optionsFor(target, ctx.opts);
        for (const auto& [name, raw] : dict.items()) {
            const auto value = Value::of(raw);
            if (name.rfind(mark + ":alias:", 0) == 0) {
                const auto shortcutName = name.substr(mark.size() + 7), key = std::string(shortcut::kSettingPrefix) + shortcutName;
                if (value.type != Value::String || value.text().empty()) continue;
                auto command = value.text();
                if (std::none_of(prefixes.begin(), prefixes.end(), [&](const auto& prefix) { return command.rfind(prefix, 0) == 0; })) command = prefixes[0] + command;
                if (!shortcut::validName(shortcutName) || !shortcut::validCommand(command)) {
                    notes.add("快捷指令的名称或内容超出 DiceNext 的限制，未导入", target.id + "/" + shortcutName); continue;
                }
                const bool written = target.group ? legacyv2::upsertImportedGroupSetting(ctx.db, scoped, target.id, key, command)
                                                  : putUserSetting(ctx, target.id, "", key, command);
                if (written) ++counts.shortcuts;
                else notes.add("已有同名快捷指令，保留现有内容", target.id + "/" + shortcutName, "skipped");
                continue;
            }
            if (name.rfind(mark, 0) != 0 || (target.group && name == "$g回合数") || name == "$g当前回合先攻值") continue;
            if (value.type < 0 || value.type == Value::Null) continue;
            if (value.type >= Value::Array) { notes.add("列表、字典或函数类型的变量没有对应的格式，未导入", target.id + "/" + name); continue; }
            if (putVariable(ctx, (target.group ? "g:" : "u:") + target.id + ":" + name.substr(mark.size()), value.text())) ++counts.variables;
            else notes.add(ctx.hooks.kvSet ? "变量已有其他数值，保留现有内容" : "插件存储不可用，变量未导入", target.id + "/" + name, "skipped");
        }
        if (!target.group || !dict.contains("riList")) return;
        json order = json::array();
        for (const auto& entry : Value::of(dict["riList"]).items()) {
            const auto unit = Value::of(entry).fields();
            const auto text = [&](const char* key) { return Value::of(unit.value(key, json())).text(); };
            if (text("name").empty()) continue;
            json item{{"name", text("name")}, {"val", static_cast<int>(Value::of(unit.value("val", json())).integer().value_or(0))}};
            if (const auto owner = address(text("uid"), ctx.opts)) item["uid"] = owner.id;
            order.push_back(std::move(item));
        }
        if (order.empty()) return;
        if (!legacyv2::upsertImportedGroupSetting(ctx.db, scoped, target.id, "init", order.dump())) {
            notes.add("保留现有的先攻列表", target.id, "skipped"); return;
        }
        const auto turn = Value::of(dict.value("$g回合数", json())).integer().value_or(0);
        if (turn > 0 && turn < static_cast<long long>(order.size()))
            legacyv2::upsertImportedGroupSetting(ctx.db, scoped, target.id, "init_turn",
                json{{"round", 1}, {"current", order[static_cast<size_t>(turn)]["name"]}}.dump());
    });
    notes.flush(result);
}

// ─── 群、成员与名单 ──────────────────────────────────────────

inline std::set<std::string> names(const json& value) {
    std::set<std::string> out;
    if (value.is_object()) { for (const auto& [name, unused] : value.items()) out.insert(name); }
    else if (value.is_array()) for (const auto& item : value) {
        if (item.is_string()) out.insert(item.get<std::string>());
        else if (item.is_object() && item.contains("name") && item["name"].is_string()) out.insert(item["name"].get<std::string>());
    }
    return out;
}

/// 名片模板与入群欢迎词里能直接换成 DiceNext 写法的变量；其余的名字放进 unknown。
inline std::string simpleTemplate(std::string text, const std::map<std::string, std::string>& variables, bool attributesAllowed,
                                  std::set<std::string>& unknown) {
    std::string out;
    for (size_t i = 0; i < text.size();) {
        if (text.compare(i, 2, "\\n") == 0) { out += '\n'; i += 2; continue; }
        const auto end = text[i] == '{' ? text.find('}', i) : std::string::npos;
        if (end == std::string::npos) { out += text[i++]; continue; }
        const auto name = trim(text.substr(i + 1, end - i - 1));
        if (const auto it = variables.find(name); it != variables.end()) out += it->second;
        else {
            const bool plain = attributesAllowed && !name.empty() && name.find_first_of("$?:+-*/%<>='\"`(), ") == std::string::npos;
            out += "{" + name + "}";
            if (!plain) unknown.insert(name);
        }
        i = end + 1;
    }
    return out;
}

struct GroupCounts { int groups = 0, settings = 0, profiles = 0; };

inline void readGroups(Context& ctx, const Table& db) {
    db.each("group_info", {"id", "data"}, [&](const Table::Row& row) {
        const auto data = parseObject(row.text(1));
        auto& group = ctx.groups[row.text(0)];
        group.log = data.value("logCurName", json()).is_string() ? data["logCurName"].get<std::string>() : std::string();
        group.logOn = data.value("logOn", json()).is_boolean() && data["logOn"].get<bool>();
    });
    db.each("group_player_info", {"group_id", "user_id", "name", "auto_set_name_template", "dice_side_num", "last_command_time"},
        [&](const Table::Row& row) {
            ctx.players[{row.text(0), row.text(1)}] = {row.text(2), row.text(3), row.integer(4), row.integer(5)};
        });
}

inline std::string ruleSystemName(const std::string& system) {
    const auto name = lower(system);
    if (name == "dnd" || name == "dnd5e" || name == "5e") return "dnd5e";
    if (name.empty() || name == "coc" || name == "coc7") return "coc7";
    return system;
}

inline GroupCounts importGroups(Context& ctx, const Table& db, int defaultCocRule, ImportResult& result) {
    GroupCounts counts;
    Notes notes;
    auto* st = ctx.db.getStorage();
    if (!st) throw std::runtime_error("群设置数据库不可用");
    std::set<std::string> bots;
    st->transaction([&] {
        db.each("group_info", {"id", "data"}, [&](const Table::Row& row) {
            const auto id = row.text(0);
            if (interfaceTest(id) || id.rfind("PG-", 0) == 0) return;
            const auto target = address(id, ctx.opts);
            if (!target || !target.group) { notes.add("来自 DiceNext 不支持的平台，未导入", id); return; }
            const auto data = parseObject(row.text(1));
            const auto scoped = optionsFor(target, ctx.opts);
            const auto text = [&](const char* key) { return data.contains(key) && data[key].is_string() ? data[key].get<std::string>() : std::string(); };
            const auto number = [&](const char* key) { return data.contains(key) && data[key].is_number() ? data[key].get<long long>() : 0LL; };
            const auto put = [&](const std::string& key, const std::string& value) {
                if (legacyv2::upsertImportedGroupSetting(ctx.db, scoped, target.id, key, value)) ++counts.settings;
                else notes.add("保留现有群设置；未授权覆盖数据", target.id + "/" + key, "skipped");
            };
            ++counts.groups;
            if (const auto active = data.value("diceIdActiveMap", json()); active.is_object() && !active.empty()
                && std::none_of(active.begin(), active.end(), [](const json& on) { return on.is_boolean() && on.get<bool>(); }))
                put("enabled", "0");
            if (const auto inviter = address(text("inviteUserId"), ctx.opts)) put("inviter", inviter.id);
            const auto system = ruleSystemName(text("system"));
            // 海豹的规则由群决定。COC7 也要写入，否则会改用人物卡类型或后台的默认规则。
            if (!text("system").empty()) put("ruleSystem", system);
            if (system == "dnd5e") put("dndMode", "1");
            auto side = number("diceSideNum");
            if (const auto expression = text("diceSideExpr"); !side && !expression.empty()) {
                if (expression.find_first_not_of("0123456789") == std::string::npos && expression.size() < 7) side = std::stoll(expression);
                else notes.add("默认骰为算式，DiceNext 只支持面数", target.id + "：" + expression);
            }
            if (side > 0 && side != 100) put("groupDefaultDice", std::to_string(side));
            if (const auto rule = number("cocRuleIndex"); rule != defaultCocRule) {
                if (rule >= 0 && rule <= 5) put("cocRule", std::to_string(rule));
                else notes.add("DiceNext 没有这种 COC 房规，未导入", target.id + "：规则" + std::to_string(rule));
            }
            if (const auto welcome = text("groupWelcomeMessage"); !welcome.empty()) {
                std::set<std::string> unknown;
                const auto converted = simpleTemplate(welcome, {{"$t玩家", "{nick}"}, {"$t玩家_RAW", "{nick}"}, {"$t帐号昵称", "{nick}"}, {"$t账号昵称", "{nick}"},
                    {"$t帐号ID_RAW", "{user}"}, {"$t账号ID_RAW", "{user}"}, {"$t帐号ID", "{user}"}, {"$t账号ID", "{user}"}}, false, unknown);
                if (data.value("showGroupWelcome", json()) != json(true)) notes.add("入群欢迎词在海豹中是关闭的，未导入", target.id);
                else {
                    put("welcome", converted);
                    if (!unknown.empty()) notes.add("入群欢迎词含有 DiceNext 没有的变量，请检查：{" + *unknown.begin() + "}", target.id);
                }
            }
            if (const auto teams = data.value("playerGroups", json()); teams.is_object() && !teams.empty()) {
                json list = json::object();
                for (const auto& [name, people] : teams.items()) {
                    json ids = json::array();
                    if (people.is_array()) for (const auto& person : people)
                        if (person.is_string()) if (const auto member = address(person.get<std::string>(), ctx.opts)) ids.push_back(member.id);
                    if (!name.empty() && !ids.empty()) list[name] = {{"members", ids}};
                }
                if (!list.empty()) put("teams", json{{"active", ""}, {"list", list}}.dump());
            }
            const auto on = names(data.value("activatedExtList", json())), off = names(data.value("inactivatedExtSet", json()));
            if (off.count("reply") && !on.count("reply")) put("replyDisabled", "1");
            if (off.count("log") && !on.count("log")) put("logEnabled", "0");
            for (const auto& name : off) if (ctx.plugins.count(name) && !on.count(name))
                notes.add("海豹中在该群关闭了插件，DiceNext 的插件对全部群生效", target.id + "/" + name);
            for (const auto& bot : names(data.value("botList", json()))) if (const auto other = address(bot, ctx.opts)) bots.insert(other.id);
        });
        for (const auto& bot : bots) {
            const auto rows = st->get_all<BanlistRow>(orm::where(orm::c(&BanlistRow::targetType) == 0
                and orm::c(&BanlistRow::targetId) == bot and orm::c(&BanlistRow::listType) == 2));
            if (!rows.empty()) continue;
            BanlistRow row; row.targetId = bot; row.listType = 2; row.reason = "海豹骰娘名单"; row.createdAt = utils::nowIso8601();
            st->insert(row);
        }
        for (const auto& [id, player] : ctx.players) {
            if (interfaceTest(id.first)) continue;
            const bool privateChat = id.first.rfind("PG-", 0) == 0;
            const auto user = address(id.second, ctx.opts), group = privateChat ? Address{} : address(id.first, ctx.opts);
            if (!user || user.group || (!group && !privateChat)) continue;
            // 海豹为每个发过言的人都留一行，只迁移用过指令的人。
            if (!player.lastCommand && !player.side && player.nameTemplate.empty()) continue;
            const auto put = [&](const std::string& key, const std::string& value) {
                if (!putUserSetting(ctx, user.id, group.id, key, value)) notes.add("保留现有的个人设置", user.id + "/" + key, "skipped");
            };
            if (!player.name.empty()) put("nick", player.name);
            if (player.side > 0) put("defaultDice", std::to_string(player.side));
            if (!player.nameTemplate.empty()) {
                std::set<std::string> unknown;
                const auto card = simpleTemplate(player.nameTemplate, {{"$t玩家_RAW", "{nick}"}, {"$t玩家", "{nick}"}}, true, unknown);
                if (unknown.empty()) { put("snTemplate", card); put("snAuto", "1"); }
                else notes.add("名片格式含有 DiceNext 不支持的算式，未导入", user.id + "：" + player.nameTemplate);
            }
            ++counts.profiles;
        }
        return true;
    });
    notes.flush(result);
    return counts;
}

/// 拉黑（-30）与信任（30）；只有怒气值的记录不影响使用，不迁移。
inline int importBans(Context& ctx, const Table& db, ImportResult& result) {
    auto* st = ctx.db.getStorage();
    if (!st) throw std::runtime_error("名单数据库不可用");
    int imported = 0;
    Notes notes;
    st->transaction([&] {
        db.each("ban_info", {"id", "data"}, [&](const Table::Row& row) {
            const auto data = parseObject(row.text(1));
            const auto id = row.text(0).empty() ? data.value("ID", std::string()) : row.text(0);
            const int rank = data.contains("rank") && data["rank"].is_number_integer() ? data["rank"].get<int>() : 0;
            if (rank != -30 && rank != 30) return;
            const auto target = address(id, ctx.opts);
            if (!target) { if (!interfaceTest(id)) notes.add("来自 DiceNext 不支持的平台，未导入", id); return; }
            const int type = target.group ? 1 : 0, list = rank < 0 ? 0 : 1;
            const auto rows = st->get_all<BanlistRow>(orm::where(orm::c(&BanlistRow::targetType) == type
                and orm::c(&BanlistRow::targetId) == target.id));
            if (std::any_of(rows.begin(), rows.end(), [&](const auto& it) { return it.listType == list; })) { ++imported; return; }
            if (!rows.empty() && rows.front().listType != 2 && !ctx.opts.overwriteData) {
                notes.add("已在 DiceNext 的另一份名单中，保留现有设置", target.id, "skipped"); return;
            }
            BanlistRow entry;
            entry.targetType = type; entry.targetId = target.id; entry.listType = list;
            if (const auto reasons = data.value("reasons", json()); reasons.is_array())
                for (const auto& reason : reasons) if (reason.is_string() && !reason.get_ref<const std::string&>().empty())
                    entry.reason += (entry.reason.empty() ? "" : "；") + reason.get<std::string>();
            if (entry.reason.empty()) entry.reason = "海豹名单";
            const auto time = data.contains("banTime") && data["banTime"].is_number_integer() ? data["banTime"].get<long long>() : 0;
            entry.createdAt = time > 0 ? utils::timestampToIso8601(std::chrono::system_clock::from_time_t(static_cast<std::time_t>(time))) : utils::nowIso8601();
            for (const auto& old : rows) if (old.listType != 2) st->remove<BanlistRow>(old.id);
            st->insert(entry); ++imported;
        });
        return true;
    });
    notes.flush(result);
    return imported;
}

// ─── 跑团日志 ────────────────────────────────────────────────

struct LogCounts { int logs = 0, messages = 0; };

/// 每份日志记下海豹的编号与最后一条，重复导入时只补新增的内容。
inline LogCounts importLogs(Context& ctx, const Table& db, ImportResult& result) {
    auto* st = ctx.db.getLogStorage();
    if (!st) throw std::runtime_error("日志数据库不可用");
    LogCounts counts;
    Notes notes;
    std::map<std::string, std::pair<GameLogRow, json>> known;
    for (const auto& row : st->get_all<GameLogRow>()) {
        auto meta = json::parse(row.customRules, nullptr, false);
        if (!meta.is_object() || !meta.contains("sealLog") || !meta["sealLog"].is_string()) continue;
        const auto key = meta["sealLog"].get<std::string>();
        known.emplace(key, std::make_pair(row, std::move(meta)));
    }
    struct Entry { long long id, created; std::string name, group; };
    std::vector<Entry> entries;
    db.each("logs", {"id", "created_at", "name", "group_id"}, [&](const Table::Row& row) {
        entries.push_back({row.integer(0), row.integer(1), row.text(2), row.text(3)});
    }, "ORDER BY id");
    const auto iso = [](long long seconds) {
        return utils::timestampToIso8601(std::chrono::system_clock::from_time_t(static_cast<std::time_t>(seconds)));
    };
    for (const auto& entry : entries) {
        if (interfaceTest(entry.group) || entry.group.rfind("PG-", 0) == 0) continue;
        const auto target = address(entry.group, ctx.opts);
        if (!target) { notes.add("来自 DiceNext 不支持的平台，未导入", entry.name); continue; }
        const auto key = entry.group + "/" + std::to_string(entry.id) + "/" + entry.name;
        const auto found = known.find(key);
        json meta = found == known.end() ? json{{"sealLog", key}, {"sealLast", 0}} : found->second.second;
        const auto last = meta.value("sealLast", 0LL);
        const auto group = ctx.groups.find(entry.group);
        const bool current = group != ctx.groups.end() && group->second.log == entry.name;
        const bool active = current && group->second.logOn;
        int added = 0, logId = found == known.end() ? 0 : found->second.first.id;
        st->transaction([&] {
            GameLogRow log;
            if (logId) log = found->second.first;
            else {
                log.groupId = target.id; log.name = entry.name; log.players = "[]";
                log.status = static_cast<int>(active ? GameLogStatus::kActive : current ? GameLogStatus::kPaused : GameLogStatus::kCompleted);
                log.createdAt = entry.created > 0 ? iso(entry.created) : utils::nowIso8601();
                log.customRules = meta.dump();
                logId = log.id = st->insert(log);
            }
            long long newest = last;
            db.each("log_items", {"id", "nickname", "im_userid", "time", "message", "command_info", "user_uniform_id", "raw_msg_id", "removed"},
                [&](const Table::Row& row) {
                    newest = (std::max)(newest, row.integer(0));
                    if (!row.null(8) && row.integer(8)) return;   // 已撤回
                    GameLogMessageRow line;
                    line.logId = logId;
                    line.sender = row.text(1);
                    const auto user = address(row.text(6), ctx.opts);
                    line.userId = user ? user.id : row.text(2);
                    line.createdAt = iso(row.integer(3));
                    line.content = legacyv2::legacyRepairUtf8(row.text(4));
                    line.images = logimages::refs(line.content);
                    if (line.images.empty()) line.images = "[]";
                    if (const auto info = json::parse(row.text(5), nullptr, false); info.is_object() && !info.empty()) line.commandInfo = info.dump();
                    line.messageId = row.text(7);
                    st->insert(line); ++added;
                }, "WHERE log_id=" + std::to_string(entry.id) + " AND id>" + std::to_string(last) + " ORDER BY id");
            meta["sealLast"] = newest;
            log.customRules = meta.dump();
            st->update(log);
            return true;
        });
        counts.messages += added;
        ++counts.logs;
        if (found == known.end() && active) {
            const auto scoped = optionsFor(target, ctx.opts);
            if (legacyv2::upsertImportedGroupSetting(ctx.db, scoped, target.id, "activeLog", std::to_string(logId)))
                legacyv2::upsertImportedGroupSetting(ctx.db, scoped, target.id, "activeLogName", entry.name);
            else {
                auto log = st->get<GameLogRow>(logId); log.status = static_cast<int>(GameLogStatus::kPaused); st->update(log);
                notes.add("该群在 DiceNext 已有进行中的日志，迁入的日志设为暂停", entry.name, "skipped");
            }
        }
    }
    notes.flush(result);
    return counts;
}

#include "seal_import_config.inc"
#include "seal_import_text.inc"
#include "seal_import_reply.inc"
#include "seal_import_files.inc"
#include "seal_import_run.inc"

}  // namespace dice::sealimport
