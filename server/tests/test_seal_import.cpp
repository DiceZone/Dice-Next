#include "test_framework.h"
#include "legacy_import_test_support.h"
#include "../src/adapter/adapter_manager.h"
#include "../src/core/character/card_store.h"
#include "../src/core/command_router.h"
#include "../src/core/mod/js_plugin_manager.h"
#include "../src/service/legacy_archive.h"
#include "../src/storage/seal_import.h"

using namespace dice;
using namespace dice::sealimport;
namespace {
/// A small but complete SealDice data directory, built from the formats its
/// sources write; every name and number is made up.
struct SealFixture {
    fs::path previous = fs::current_path();
    fs::path root = fs::temp_directory_path() / ("dicenext-seal-import-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::path seal = "seal/data";
    Database db;
    ConfigManager cfg{"config"};
    I18n i18n{res::utf8(fs::path(__FILE__).parent_path().parent_path() / "i18n")};
    std::map<std::string, std::string> store;
    SealFixture() {
        if (!fs::create_directory(root)) throw std::runtime_error("cannot create isolated fixture");
        fs::current_path(root); fs::create_directories(seal / "default");
        if (!db.open("app.db") || !i18n.load()) throw std::runtime_error("cannot open isolated database");
        cfg.resetDefault();
    }
    ~SealFixture() {   // Synthetic data only; remove the unique temp directory this fixture created.
        db.close(); fs::current_path(previous);
        std::error_code ec; fs::remove_all(root, ec);
    }
    void file(const std::string& path, const std::string& text) {
        const auto target = seal / res::fromUtf8(path);
        fs::create_directories(target.parent_path()); std::ofstream(target, std::ios::binary) << text;
    }
    void sql(const char* name, const std::string& statements) {
        sqlite3* handle = nullptr; char* error = nullptr;
        if (sqlite3_open(res::utf8(seal / "default" / name).c_str(), &handle) != SQLITE_OK
            || sqlite3_exec(handle, statements.c_str(), nullptr, nullptr, &error) != SQLITE_OK) {
            const std::string message = error ? error : "open failed"; sqlite3_free(error); sqlite3_close(handle);
            throw std::runtime_error(message);
        }
        sqlite3_close(handle);
    }
    void schema() {
        sql("data.db", "CREATE TABLE attrs(id TEXT PRIMARY KEY,data BLOB,attrs_type TEXT,binding_sheet_id TEXT DEFAULT '',name TEXT,owner_id TEXT,sheet_type TEXT,is_hidden INTEGER,created_at INTEGER,updated_at INTEGER);"
            "CREATE TABLE group_info(id TEXT PRIMARY KEY,created_at INTEGER,updated_at INTEGER,data BLOB);"
            "CREATE TABLE group_player_info(id INTEGER PRIMARY KEY,group_id TEXT,user_id TEXT,name TEXT,created_at INTEGER,updated_at INTEGER,last_command_time INTEGER,dice_side_num INTEGER,auto_set_name_template TEXT,dice_side_expr TEXT);"
            "CREATE TABLE ban_info(id TEXT PRIMARY KEY,ban_updated_at INTEGER,updated_at INTEGER,data BLOB);");
    }
    void attrs(const std::string& id, const std::string& type, const json& dict, const std::string& name = "", const std::string& owner = "", const std::string& binding = "") {
        std::string blob = json{{"t", 7}, {"v", {{"dict", dict}}}}.dump(), quoted;
        for (const char c : blob) { quoted += c; if (c == '\'') quoted += c; }
        sql("data.db", "INSERT INTO attrs(id,data,attrs_type,binding_sheet_id,name,owner_id) VALUES('" + id + "','" + quoted + "','" + type + "','" + binding + "','" + name + "','" + owner + "')");
    }
    Hooks hooks() {
        Hooks out;
        out.kvGet = [this](const std::string& key) -> std::optional<std::string> { const auto it = store.find(key); return it == store.end() ? std::nullopt : std::optional(it->second); };
        out.kvSet = [this](const std::string& key, const std::string& value) { store[key] = value; };
        return out;
    }
    json run(ReplyManager& replies, const ImportOptions& opts = {}, const fs::path& from = {}) {
        return runImport(db, cfg, i18n, replies, from.empty() ? seal : from, nullptr, hooks(), opts);
    }
    std::string userSetting(const std::string& user, const std::string& group, const std::string& key) {
        const auto rows = db.getStorage()->get_all<UserSettingRow>(orm::where(orm::c(&UserSettingRow::userId) == user
            and orm::c(&UserSettingRow::groupId) == group and orm::c(&UserSettingRow::key) == key));
        return rows.empty() ? std::string("<none>") : rows.front().value;
    }
    std::string groupSetting(const std::string& group, const std::string& key) {
        const auto rows = db.getStorage()->get_all<GroupSettingRow>(orm::where(orm::c(&GroupSettingRow::groupId) == group and orm::c(&GroupSettingRow::key) == key));
        return rows.empty() ? std::string("<none>") : rows.front().value;
    }
};
json integer(long long value) { return {{"t", 0}, {"v", value}}; }
json text(const std::string& value) { return {{"t", 2}, {"v", value}}; }
json computed(const std::string& expression, const json& attrs = json::object()) { return {{"t", 5}, {"v", {{"expr", expression}, {"attrs", attrs}}}}; }
bool present(const char* path) { return fs::is_regular_file(res::fromUtf8(path)); }
json document(const char* path) { return json::parse(readFile(res::fromUtf8(path))); }
bool reported(const json& report, const std::string& part) { return report["diagnostics"].dump().find(part) != std::string::npos; }
std::string failure(const json& report) { return report["errors"].dump(); }
}

TEST(SealImport, CardsKeepTheirGroupBindingsAndSpecialAttributes) {
    SealFixture f; f.schema();
    f.attrs("card-1", "character", {{"力量", integer(60)}, {"敏捷", integer(55)}, {"武器", text("左轮")}, {"伤害", computed("力量/5+1")}, {"$sheetType", text("coc7")}}, "希亚", "QQ:10001");
    f.attrs("QQ-Group:20001-QQ:10001", "group_user", json::object(), "", "", "card-1");
    // 没有绑卡的群：群内数据自成一张卡。
    f.attrs("QQ-Group:20002-QQ:10001", "group_user", {{"hp", integer(9)}, {"$buff_hp", integer(3)}, {"$buff_力量", integer(2)}, {"DSS", integer(1)},
        {"$法术位_1", integer(2)}, {"$法术位上限_1", integer(4)}, {"$stp_力量", integer(1)},
        {"运动", computed("pbCalc(this.base, this.factor, 力量)", {{"base", integer(0)}, {"factor", integer(1)}})},
        {"隐匿", computed("pbCalc(this.base, this.factor, 敏捷)", {{"base", integer(2)}, {"factor", integer(0)}})}});
    f.attrs("UI-Group:1-UI:2", "group_user", {{"力量", integer(1)}});
    f.sql("data.db", "INSERT INTO group_player_info(group_id,user_id,name,last_command_time,dice_side_num,auto_set_name_template) VALUES"
        "('QQ-Group:20002','QQ:10001','小希',5,20,'{$t玩家_RAW} hp{hp}/{hpmax}'),('QQ-Group:20002','QQ:10002','路人',0,0,'')");
    ReplyManager replies(f.db, f.cfg);
    const auto report = f.run(replies);
    ASSERT_EQ(failure(report), "[]");
    ASSERT_EQ(report["source"], "seal"); ASSERT_EQ(report["cards"], 2); ASSERT_EQ(report["cardUsers"], 1);
    CharacterCardStore cards(f.db);
    ASSERT_EQ(f.userSetting("10001", "20001", "cardBind"), "希亚"); ASSERT_EQ(f.userSetting("10001", "20002", "cardBind"), "小希");
    ASSERT_EQ(cards.getAttr("10001", "20001", "力量").value_or(0), 60);
    ASSERT_EQ(cards.getAttr("10001", "20002", "hp").value_or(0), 9);
    ASSERT_EQ(cards.getAttr("10001", "20002", "临时生命值").value_or(0), 3);
    ASSERT_EQ(cards.getAttr("10001", "20002", "dssuccess").value_or(0), 1);
    ASSERT_EQ(cards.getAttr("10001", "20002", "ss1").value_or(0), 2); ASSERT_EQ(cards.getAttr("10001", "20002", "ssmax1").value_or(0), 4);
    ASSERT_TRUE(cards.getAttr("10001", "20002", "力量豁免*").has_value()); ASSERT_TRUE(cards.getAttr("10001", "20002", "运动*").has_value());
    ASSERT_EQ(cards.getAttr("10001", "20002", "隐匿*0").value_or(0), 2);
    ASSERT_EQ(f.userSetting("10001", "20002", "buff:力量"), "2");
    ASSERT_EQ(f.userSetting("10001", "20002", "nick"), "小希"); ASSERT_EQ(f.userSetting("10001", "20002", "defaultDice"), "20");
    ASSERT_EQ(f.userSetting("10001", "20002", "snTemplate"), "{nick} hp{hp}/{hpmax}"); ASSERT_EQ(f.userSetting("10001", "20002", "snAuto"), "1");
    ASSERT_EQ(f.userSetting("10002", "20002", "nick"), "<none>");
    // 再次导入不产生重复的卡，也不覆盖之后的改动。
    cards.setAttr("10001", "20001", "力量", 61);
    ASSERT_EQ(failure(f.run(replies)), "[]");
    ASSERT_EQ(cards.getAttr("10001", "20001", "力量").value_or(0), 61);
    ASSERT_EQ(f.db.getCardStorage()->count<CharacterCardRow>(), 2);
}

TEST(SealImport, GroupsListsVariablesAndLogs) {
    SealFixture f; f.schema();
    f.sql("data.db", "INSERT INTO group_info(id,data) VALUES('QQ-Group:20001','{\"system\":\"dnd5e\",\"cocRuleIndex\":2,\"diceSideNum\":20,\"inviteUserId\":\"QQ:10001\","
        "\"logCurName\":\"第一章\",\"logOn\":true,\"showGroupWelcome\":true,\"groupWelcomeMessage\":\"欢迎{$t玩家}\",\"playerGroups\":{\"调查员\":[\"QQ:10001\",\"QQ:10002\"]},"
        "\"diceIdActiveMap\":{\"QQ:1\":false},\"botList\":{\"QQ:30001\":true},\"inactivatedExtSet\":{\"reply\":{}},\"activatedExtList\":[{\"name\":\"log\"}]}');"
        "INSERT INTO group_info(id,data) VALUES('QQ-Group:20002','{\"system\":\"coc7\"}'),('QQ-Group:20003','{}');"
        "INSERT INTO ban_info(id,data) VALUES('QQ:10003','{\"rank\":-30,\"reasons\":[\"刷屏\"],\"banTime\":1700000000}'),('QQ-Group:20009','{\"rank\":30}'),('QQ:10004','{\"rank\":-10}')");
    f.attrs("QQ:10001", "user", {{"$m金币", integer(5)}, {"$m:alias:侦查", text(".ra 侦查")}, {"$m:alias:带 空格", text(".ra 侦查")}, {"$m:alias:斗殴", text("ra 斗殴")}});
    f.attrs("QQ-Group:20001", "group", {{"$g进度", text("二")}, {"$g回合数", integer(1)},
        {"riList", {{"t", 6}, {"v", {{"list", json::array({{{"t", 7}, {"v", {{"dict", {{"name", text("希亚")}, {"val", integer(18)}, {"uid", text("QQ:10001")}}}}}},
            {{"t", 7}, {"v", {{"dict", {{"name", text("地精")}, {"val", integer(9)}}}}}}})}}}}}});
    f.sql("data-logs.db", "CREATE TABLE logs(id INTEGER PRIMARY KEY,name TEXT,group_id TEXT,extra TEXT,created_at INTEGER,updated_at INTEGER);"
        "CREATE TABLE log_items(id INTEGER PRIMARY KEY,log_id INTEGER,group_id TEXT,nickname TEXT,im_userid TEXT,time INTEGER,message TEXT,is_dice INTEGER,command_id INTEGER,command_info TEXT,raw_msg_id TEXT,user_uniform_id TEXT,removed INTEGER,parent_id INTEGER);"
        "INSERT INTO logs(id,name,group_id,created_at) VALUES(1,'第一章','QQ-Group:20001',1700000000),(2,'序章','QQ-Group:20001',1690000000);"
        "INSERT INTO log_items(id,log_id,nickname,im_userid,time,message,command_info,raw_msg_id,user_uniform_id,removed) VALUES"
        "(1,1,'希亚','10001',1700000001,'你好','','m1','QQ:10001',NULL),(2,1,'希亚','10001',1700000002,'撤回了','','m2','QQ:10001',1),(3,2,'希亚','10001',1690000001,'开始','','m3','QQ:10001',NULL)");
    ReplyManager replies(f.db, f.cfg);
    auto report = f.run(replies);
    ASSERT_EQ(failure(report), "[]");
    ASSERT_EQ(f.groupSetting("20001", "ruleSystem"), "dnd5e"); ASSERT_EQ(f.groupSetting("20001", "enabled"), "0");
    ASSERT_EQ(f.groupSetting("20002", "ruleSystem"), "coc7"); ASSERT_EQ(f.groupSetting("20003", "ruleSystem"), "<none>");
    ASSERT_EQ(f.groupSetting("20001", "cocRule"), "2"); ASSERT_EQ(f.groupSetting("20001", "groupDefaultDice"), "20");
    ASSERT_EQ(f.groupSetting("20001", "inviter"), "10001"); ASSERT_EQ(f.groupSetting("20001", "welcome"), "欢迎{nick}");
    ASSERT_EQ(f.groupSetting("20001", "replyDisabled"), "1"); ASSERT_EQ(f.groupSetting("20001", "logEnabled"), "<none>");
    ASSERT_EQ(json::parse(f.groupSetting("20001", "teams"))["list"]["调查员"]["members"].size(), size_t(2));
    const auto order = json::parse(f.groupSetting("20001", "init"));
    ASSERT_EQ(order.size(), size_t(2)); ASSERT_EQ(order[0]["uid"], "10001"); ASSERT_EQ(order[1]["val"], 9);
    ASSERT_EQ(json::parse(f.groupSetting("20001", "init_turn"))["current"], "地精");
    ASSERT_EQ(f.store["u:10001:金币"], "5"); ASSERT_EQ(f.store["g:20001:进度"], "二"); ASSERT_TRUE(!f.store.count("g:20001:回合数"));
    ASSERT_EQ(f.userSetting("10001", "", std::string(shortcut::kSettingPrefix) + "侦查"), ".ra 侦查"); ASSERT_EQ(report["shortcuts"], 2);
    ASSERT_EQ(f.userSetting("10001", "", std::string(shortcut::kSettingPrefix) + "斗殴"), ".ra 斗殴"); ASSERT_TRUE(reported(report, "带 空格"));
    const auto bans = f.db.getStorage()->get_all<BanlistRow>();
    ASSERT_EQ(bans.size(), size_t(3)); ASSERT_EQ(report["blacklist"], 2);
    for (const auto& ban : bans) if (ban.targetId == "10003") { ASSERT_EQ(ban.listType, 0); ASSERT_EQ(ban.reason, "刷屏"); }
    ASSERT_EQ(report["logs"], 2); ASSERT_EQ(report["logMessages"], 2);
    const auto logs = f.db.getLogStorage()->get_all<GameLogRow>(orm::order_by(&GameLogRow::id));
    ASSERT_EQ(logs[0].status, static_cast<int>(GameLogStatus::kActive)); ASSERT_EQ(logs[1].status, static_cast<int>(GameLogStatus::kCompleted));
    ASSERT_EQ(f.groupSetting("20001", "activeLog"), std::to_string(logs[0].id));
    // 迁入后海豹又记了一条：只补这一条。
    f.sql("data-logs.db", "INSERT INTO log_items(id,log_id,nickname,im_userid,time,message,user_uniform_id) VALUES(4,1,'希亚','10001',1700000003,'继续','QQ:10001')");
    report = f.run(replies);
    ASSERT_EQ(report["logMessages"], 1); ASSERT_EQ(f.db.getLogStorage()->count<GameLogRow>(), 2); ASSERT_EQ(f.db.getLogStorage()->count<GameLogMessageRow>(), 3);
}

TEST(SealImport, ServiceSettingsAndTargets) {
    SealFixture f;
    f.file("default/serve.yaml", "diceMasters:\n- QQ:10001\n- UI:1001\n- DISCORD:777\nnoticeIds:\n- QQ-Group:20001\ncommandPrefix:\n- '#'\ndefaultCocRuleIndex: 1\n"
        "friendAddComment: 暗号\nrefuseGroupInvite: true\nQQEnablePoke: false\nplayerNameWrapEnable: false\nquitInactiveThreshold: 100h0m0s\naliveNoticeEnable: true\n");
    ReplyManager replies(f.db, f.cfg);
    ImportOptions opts; opts.targetAdapterId = "7"; opts.overwriteData = true;
    const auto report = f.run(replies, opts);
    ASSERT_EQ(failure(report), "[]"); ASSERT_EQ(report["masters"], 2); ASSERT_EQ(report["notices"], 1);
    const auto masters = f.cfg.get<json>("dice/masters", json());
    ASSERT_EQ(masters[masters.size() - 2]["adapter_id"], "7"); ASSERT_EQ(masters.back()["platform"], "discord"); ASSERT_EQ(masters.back()["adapter_id"], "");
    ASSERT_EQ(f.cfg.get<json>("dice/command_prefixes", json()), json::array({"#"})); ASSERT_EQ(f.cfg.get<int>("dice/default_coc_rule", 0), 1);
    ASSERT_EQ(f.cfg.get<std::string>("events/friend_policy", ""), "keyword"); ASSERT_EQ(f.cfg.get<std::string>("events/group_invite_policy", ""), "reject");
    ASSERT_FALSE(f.cfg.get<bool>("events/poke_enabled", true)); ASSERT_EQ(f.cfg.get<int>("dice/group_clean_days", 0), 5);
    ASSERT_TRUE(reported(report, "定时存活通知"));
}

TEST(SealImport, CustomTextsExpandNestedTemplates) {
    SealFixture f;
    f.file("default/serve.yaml", "{}\n");
    f.file("default/configs/text-template.yaml",
        "COC:\n  判定_大成功:\n  - ['好耶大成功', 1]\n  检定:\n  - ['{$t原因 ? ''由于'' + $t原因 + ''，''}{$t玩家}检定：{$t结果文本}', 1]\n"
        "  检定_单项结果文本:\n  - ['{$t检定表达式文本}={$t骰子出目}/{$t判定值} {$t判定结果}', 1]\n"
        "娱乐:\n  今日人品:\n  - ['{$t玩家}今天{% $t人品 > 95 ? ''欧'', $t人品 > 50 ? ''平'', 1 ? ''非'' %}', 1]\n  - ['人品{$t人品}', 3]\n"
        "核心:\n  骰子名字:\n  - ['希亚', 1]\n  骰子崩溃:\n  - ['坏了', 1]\n  昵称_重置:\n  - ['换回来了', 1]\n"
        "日志:\n  记录_新建:\n  - ['新日志{$t未知}', 1]\n");
    ReplyManager replies(f.db, f.cfg);
    const auto report = f.run(replies);
    ASSERT_EQ(failure(report), "[]");
    const auto value = [&](const std::string& key) {
        const auto rows = f.db.getStorage()->get_all<I18nOverrideRow>(orm::where(orm::c(&I18nOverrideRow::key) == key));
        return rows.empty() ? std::string("<none>") : rows.front().value;
    };
    ASSERT_EQ(value("dice.level.critical"), "好耶大成功");
    ASSERT_EQ(value("dice.check.result"), "{nick}检定：{roll}/{rate} {level}");
    ASSERT_EQ(value("dice.check.result_reason"), "由于{reason}，{nick}检定：{roll}/{rate} {level}");
    ASSERT_TRUE(value("fun.jrrp").find("{grade:res?96=欧&51=平&else=非}") != std::string::npos);
    ASSERT_EQ(f.cfg.get<std::string>("dice/self_name", ""), "希亚");
    ASSERT_EQ(value("log.new"), "<none>"); ASSERT_EQ(value("legacy.seal.日志:记录_新建"), "新日志{$t未知}");
    ASSERT_EQ(value("legacy.seal.核心:骰子崩溃"), "坏了");
    ASSERT_TRUE(report["customTextDetails"].dump().find("unavailable variable: $t未知") != std::string::npos);
    // 所有对应的文案键都要真实存在，否则导入后不会生效。
    for (const auto& target : textTargets()) {
        const std::string key = target.key;
        if (key.rfind("help.topic.", 0) == 0) continue;   // 帮助词条由覆盖项直接建立
        if (f.i18n.tr(Locale::kZhHans, key) == key) throw std::runtime_error("no such text: " + key);
    }
}

TEST(SealImport, RepliesKeepSealOrderAndUsePluginOnlyWhenNeeded) {
    SealFixture f;
    f.file("default/serve.yaml", "customReplyConfigEnable: true\n");
    f.file("default/extensions/reply/reply.yaml",
        "enable: true\ninterval: 5\nitems:\n"
        "- enable: true\n  conditions:\n  - {condType: textMatch, matchType: matchContains, value: 你好}\n  results:\n  - {resultType: replyToSender, delay: 0, message: [['泛用', 1]]}\n"
        "- enable: true\n  conditions:\n  - {condType: textMatch, matchType: matchExact, value: 你好呀}\n  results:\n  - {resultType: replyToSender, delay: 0, message: [['精确', 1]]}\n"
        "- enable: true\n  conditions:\n  - {condType: textMatch, matchType: matchMulti, value: 早|晚}\n  - {condType: textLenLimit, matchOp: le, value: 3}\n  results:\n  - {resultType: replyToSender, delay: 0, message: [['{$t玩家}安', 2], ['嗯', 1]]}\n  - {resultType: replyToSender, delay: 0, message: [['第二条', 1]]}\n"
        "- enable: true\n  conditions:\n  - {condType: textMatch, matchType: matchExact, value: 等等}\n  results:\n  - {resultType: replyToSender, delay: 2.5, message: [['来了', 1]]}\n"
        "- enable: true\n  conditions:\n  - {condType: textMatch, matchType: matchPrefix, value: 等}\n  results:\n  - {resultType: replyToSender, delay: 0, message: [['被插件条目挡在后面', 1]]}\n"
        "- enable: false\n  conditions:\n  - {condType: textMatch, matchType: matchExact, value: 关}\n  results:\n  - {resultType: replyToSender, delay: 0, message: [['关', 1]]}\n");
    ReplyManager replies(f.db, f.cfg);
    const auto report = f.run(replies);
    ASSERT_EQ(failure(report), "[]");
    ASSERT_EQ(report["replies"], 6); ASSERT_EQ(report["scriptedReplies"], 2);
    const auto first = replies.matchMessage("你好呀");
    ASSERT_FALSE(first.empty()); ASSERT_EQ(first.front().replyContent, "泛用"); ASSERT_EQ(first.front().cooldownSec, 5);
    const auto greeting = replies.matchMessage("早");
    ASSERT_EQ(greeting.size(), size_t(1)); ASSERT_TRUE(greeting.front().sealTemplate);
    ASSERT_EQ(greeting.front().results.size(), size_t(2)); ASSERT_EQ(greeting.front().results[0], "{$t玩家}安\f第二条"); ASSERT_EQ(greeting.front().resultWeights[0], 2);
    ASSERT_TRUE(replies.matchMessage("等等").empty()); ASSERT_TRUE(replies.matchMessage("关").empty());
    const auto plugin = readFile("data/plugins/js/seal-custom-reply.js");
    ASSERT_TRUE(plugin.find("来了") != std::string::npos); ASSERT_TRUE(plugin.find("被插件条目挡在后面") != std::string::npos);
}

TEST(SealImport, FilesPluginsAndPackages) {
    SealFixture f;
    f.file("default/serve.yaml", "disabledJsScripts:\n  停用的插件: true\nenableCensor: true\n");
    f.file("decks/怪谈/一.json", R"({"_title":["怪谈"],"怪谈":["一","二"]})");
    f.file("decks/坏.json", "{");
    f.file("helpdoc/自制/速查.json", R"({"mod":"自制","helpdoc":{"测试词条":"内容"}})");
    f.file("censor/words.txt", "#ignore\n甲甲\n#danger\n乙乙\n");
    f.file("censor/more.toml", "[words]\nwarning = [\"丙丙\"]\n");
    f.file("images/a.png", "\x89PNG\r\n\x1a\nxxxx");
    f.file("default/scripts/好用.js", "// ==UserScript==\n// @name 好用\n// @version 1.0.0\n// ==/UserScript==\n");
    f.file("default/scripts/停用.js", "// ==UserScript==\n// @name 停用的插件\n// ==/UserScript==\n");
    f.file("default/scripts/_builtin/x.js", "// @name x\n");
    f.file("default/extensions/好用/storage.db", "*3\r\n$3\r\nset\r\n$1\r\na\r\n$1\r\n1\r\n*3\r\n$3\r\nset\r\n$1\r\nb\r\n$1\r\n2\r\n*2\r\n$3\r\ndel\r\n$1\r\na\r\n");
    f.file("default/configs/plugin-configs.json", R"({"好用":{"pluginName":"好用","configs":{"开关":{"key":"开关","type":"bool","value":true},"词":{"key":"词","type":"template","value":["a","b"]}}}})");
    f.file("default/data/game-templates/测试规则.yaml", "name: 测试规则\nfullName: 测试用规则\nversion: 1.0.0\nauthors: [希亚]\nattrs:\n  defaults: {体质: 10}\n  defaultsComputed:\n    生命: 体质*2\n    闪避: '体质 > 5 ? 3 : 1'\nalias:\n  体质: [con]\ncommands:\n  set:\n    diceSides: 20\n    keys: [测试]\n");
    fs::create_directories("sheet/xl/worksheets"); fs::create_directories("sheet/xl/_rels");
    std::ofstream("sheet/xl/workbook.xml", std::ios::binary) << R"(<workbook><sheets><sheet name="规则" sheetId="1" r:id="rId1"/></sheets></workbook>)";
    std::ofstream("sheet/xl/_rels/workbook.xml.rels", std::ios::binary) << R"(<Relationships><Relationship Id="rId1" Target="worksheets/sheet1.xml"/></Relationships>)";
    std::ofstream("sheet/xl/sharedStrings.xml", std::ios::binary) << "<sst><si><t>Key</t></si><si><t>Synonym</t></si><si><t>Content</t></si><si><r><t>表格</t></r><r><t>词条</t></r></si><si><t>别称</t></si><si><t>A &amp; B</t></si></sst>";
    std::ofstream("sheet/xl/worksheets/sheet1.xml", std::ios::binary) << R"(<worksheet><sheetData><row r="1"><c r="A1" t="s"><v>0</v></c><c r="B1" t="s"><v>1</v></c><c r="C1" t="s"><v>2</v></c></row><row r="2"><c r="A2" t="s"><v>3</v></c><c r="B2" t="s"><v>4</v></c><c r="C2" t="s"><v>5</v></c></row></sheetData></worksheet>)";
    ASSERT_EQ(backup::zipCreate("sheet", fs::absolute(f.seal / res::fromUtf8("helpdoc/表.xlsx")), {"xl"}).exitCode, 0);
    ReplyManager replies(f.db, f.cfg);
    const auto report = f.run(replies);
    ASSERT_TRUE(present("data/decks/怪谈-一.json")); ASSERT_FALSE(present("data/decks/坏.json")); ASSERT_TRUE(reported(report, "牌堆无法读取"));
    ASSERT_EQ(document("data/helpdoc/seal/自制-速查.json")["helpdoc"]["测试词条"], "内容");
    const auto sheet = document("data/helpdoc/seal/表-规则.json");
    ASSERT_EQ(sheet["helpdoc"]["表格词条"], "A & B"); ASSERT_EQ(sheet["helpdoc"]["别称"], "&表格词条");
    const auto censor = f.cfg.get<json>("dice/censor", json());
    ASSERT_EQ(censor["words"]["乙乙"], 4); ASSERT_EQ(censor["words"]["丙丙"], 3); ASSERT_FALSE(censor["words"].contains("甲甲")); ASSERT_EQ(censor["enabled"], true);
    ASSERT_TRUE(present("data/images/a.png"));
    ASSERT_TRUE(present("data/plugins/js/好用.js")); ASSERT_TRUE(present("data/plugins/js/停用.js.disabled")); ASSERT_FALSE(present("data/plugins/js/_builtin-x.js"));
    ASSERT_EQ(f.store["ext:好用:b"], "2"); ASSERT_TRUE(!f.store.count("ext:好用:a"));
    ASSERT_EQ(f.store["cfg:好用:开关"], "1"); ASSERT_EQ(f.store["cfg:好用:词"], R"(["a","b"])");
    const auto rule = document("data/rules/测试规则.json");
    ASSERT_EQ(rule["extends"], "none"); ASSERT_EQ(rule["alias"]["体质"], json::array({"con"}));
    ASSERT_EQ(rule["derived"]["生命"], "体质*2"); ASSERT_EQ(rule["derived"]["闪避"], "体质 > 5 ? 3 : 1");
    ASSERT_EQ(rule["set"]["diceSides"], 20); ASSERT_EQ(rule["set"]["keys"], json::array({"测试"}));
    const auto parsed = rule_pack::parse(rule_pack::resolve(rule, [](const std::string&) -> const json* { return nullptr; }));
    ASSERT_EQ(parsed.defaults.at("体质"), 10); ASSERT_EQ(parsed.derived.at("闪避"), "体质 > 5 ? 3 : 1"); ASSERT_FALSE(parsed.coc);
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator("data", ec)) ASSERT_TRUE(res::utf8(entry.path().filename()).rfind("seal-import-", 0) != 0);
}

TEST(LegacyArchive, ImportsSealDatabaseAndSiblingDeckWithoutDataWrapper) {
    SealFixture f; f.schema();
    f.attrs("card-1", "character", {{"力量", integer(60)}}, "测试卡", "QQ:10001");
    f.attrs("QQ-Group:20001-QQ:10001", "group_user", json::object(), "", "", "card-1");
    f.file("decks/一.json", R"({"一":["二"]})");
    ASSERT_EQ(backup::zipCreate(f.seal, fs::absolute("seal.zip"), {"default", "decks"}).exitCode, 0);
    const auto bytes = readFile("seal.zip");
    legacy_archive::Uploads uploads;
    auto upload = uploads.take(uploads.append("", bytes.size(), 0, bytes));
    ReplyManager replies(f.db, f.cfg);
    ImportOptions opts;
    opts.archiveId = upload->identity;
    const auto report = f.run(replies, opts, upload->extract(true));
    ASSERT_EQ(failure(report), "[]");
    upload.reset();
    CharacterCardStore cards(f.db);
    ASSERT_EQ(cards.getAttr("10001", "20001", "力量").value_or(0), 60);
    ASSERT_TRUE(present("data/decks/一.json"));
}

TEST(SealImport, AcceptsBackupArchivesAndRejectsOtherFolders) {
    SealFixture f; f.schema();
    f.file("default/serve.yaml", "diceMasters:\n- QQ:10001\n");
    f.file("decks/一.json", R"({"一":["二"]})");
    ASSERT_EQ(backup::zipCreate("seal", fs::absolute("bak.zip"), {"data"}).exitCode, 0);
    ASSERT_TRUE(recognizes("bak.zip")); ASSERT_TRUE(recognizes("seal")); ASSERT_TRUE(recognizes("seal/data")); ASSERT_TRUE(recognizes("seal/data/default"));
    fs::create_directories("other/conf"); ASSERT_FALSE(recognizes("other"));
    ReplyManager replies(f.db, f.cfg);
    const auto report = f.run(replies, {}, "bak.zip");
    ASSERT_EQ(failure(report), "[]"); ASSERT_EQ(report["masters"], 1); ASSERT_TRUE(present("data/decks/一.json"));
    ASSERT_FALSE(f.run(replies, {}, "other")["ok"].get<bool>());
    // 1.5 以前的资料库要先由海豹自己升级。
    f.sql("data.db", "DROP TABLE attrs; CREATE TABLE attrs_group_user(id TEXT PRIMARY KEY,updated_at INTEGER,data BLOB)");
    ASSERT_TRUE(failure(f.run(replies)).find("1.5") != std::string::npos);
}

TEST(SealImport, TemplatesAndTheGeneratedPluginEvaluateLikeSeal) {
    SealFixture f;
    f.file("default/serve.yaml", "{}\n");
    f.file("default/extensions/reply/reply.yaml",
        "enable: true\ninterval: 0\nitems:\n"
        "- enable: true\n  conditions:\n  - {condType: textMatch, matchType: matchRegex, value: '^领(\\d+)金币$'}\n  - {condType: exprTrue, value: $m金币 < 10}\n"
        "  results:\n  - {resultType: replyToSender, delay: 0, message: [['{$m金币 = $m金币 + int($t1)}', 1]]}\n  - {resultType: replyPrivate, delay: 0, message: [['已到账', 1]]}\n");
    f.store["u:10001:金币"] = "5";
    CharacterCardStore cards(f.db); DiceEngine engine(f.cfg); LocaleResolver resolver(f.db, f.cfg); CardDeck deck; AdapterManager adapters(f.db);
    CommandRouter router(f.db, f.cfg, engine, f.i18n, resolver, cards, deck, adapters);
    const auto hooks = f.hooks();
    router.setScriptVarStore(hooks.kvGet, hooks.kvSet);
    Message msg; msg.platform = "onebot_v11"; msg.adapterId = "1"; msg.selfId = "30001"; msg.type = MessageType::kGroup;
    msg.senderId = "10001"; msg.senderName = "希亚"; msg.targetId = "20001"; msg.content = "领3金币";
    ASSERT_EQ(router.renderSealReply(msg, "{$t1}/{$m金币}/{% $m金币 > 3 ? '多', 1 ? '少' %}", {"领3金币", "3"}), "3/5/多");

    ReplyManager replies(f.db, f.cfg);
    // 自定义回复页保存的开关要原样存取。
    ReplyRule rule = reply_definition::replyRuleFromJson(json::parse(R"({"conditions":[{"type":"keyword","content":"模板"}],"results":["{$t玩家_RAW}"],"resultWeights":[1],"sealTemplate":true})"));
    ASSERT_TRUE(replies.addRule(rule) > 0); ASSERT_TRUE(replies.matchMessage("模板").front().sealTemplate);

    const auto report = f.run(replies);
    ASSERT_EQ(failure(report), "[]"); ASSERT_EQ(report["scriptedReplies"], 1);
    JsPluginManager plugins; ASSERT_TRUE(plugins.init());
    std::vector<std::string> sent;
    plugins.setSender([&](const std::string&, const std::string&, bool isPrivate, const std::string&, const std::string&, const std::string& text) {
        sent.push_back((isPrivate ? "私聊:" : "群:") + text);
    });
    plugins.setScriptFormat([&](const Message& message, const std::string& text, const std::map<std::string, std::string>& temps,
            std::map<std::string, std::string>& stored) -> std::optional<std::string> {
        if (!CommandRouter::needsSealScript(text)) return std::nullopt;
        auto result = router.renderSealText(message, text, temps);
        stored = std::move(result.stored);
        return result.ok ? std::optional(result.text) : std::nullopt;
    });
    ASSERT_EQ(plugins.loadDir("data/plugins/js"), 1);
    auto result = plugins.handleNonCommand(msg);
    ASSERT_EQ(result.reply, "8"); ASSERT_EQ(f.store["u:10001:金币"], "8");
    ASSERT_EQ(sent.size(), size_t(1)); ASSERT_EQ(sent.front(), "私聊:已到账");
    f.store["u:10001:金币"] = "10";   // 条件不再成立
    ASSERT_TRUE(plugins.handleNonCommand(msg).reply.empty());
}
