// 规则包：解析、继承、分享码、海豹模板转换，以及在群里实际使用。
#include "parity_fixture.h"
#include "core/rule_pack.h"
#include "core/seal_rule_template.h"

namespace {

namespace rp = rule_pack;

/// 内置 COC7 加上测试用的规则文件，工作目录切到临时目录。
struct RuleFixture : ParityFixture {
    std::filesystem::path previous = std::filesystem::current_path();
    explicit RuleFixture(std::initializer_list<std::pair<std::string, json>> packs = {}) {
        std::filesystem::current_path(dir.path);
        std::filesystem::create_directories("rules");
        write("coc7", {{"name", "coc7"}, {"fullName", "Call of Cthulhu 7"}, {"set", {{"keys", {"coc7"}}, {"diceSides", 100}}}});
        for (const auto& [file, pack] : packs) write(file, pack);
        reload();
        msg.extra = {{"role", "admin"}};
    }
    ~RuleFixture() {
        std::filesystem::current_path(previous);
        CommandRouter::rulePackBundles().clear();
        CommandRouter::jsGameSystemTemplates().clear();
        CommandRouter::reloadRulePacks({});
    }
    static void write(const std::string& file, const json& pack) { std::ofstream(std::filesystem::u8path("rules/" + file + ".json"), std::ios::binary) << pack.dump(); }
    static void reload() { CommandRouter::reloadRulePacks({"rules"}); }
    int attribute(const std::string& name) { return cards.getAttr(msg.senderId, msg.targetId, name).value_or(-999); }
    void group(const std::string& id) { msg.targetId = id; }
};

json d20Rule() {
    return {{"name", "adventure"}, {"fullName", "冒险规则"}, {"version", "1.2.0"}, {"author", "希亚"}, {"description", "测试用规则"},
        {"set", {{"keys", {"adv", "冒险"}}, {"diceSides", 20}, {"tip", "祝各位好运。"}}},
        {"script", "func 调整(x) { return floor((x - 10) / 2) }"},
        {"attributes", {
            {{"name", "力量"}, {"group", "六维"}, {"create", "4d1"}, {"alias", {"str"}}},
            {{"name", "敏捷"}, {"group", "六维"}, {"create", "5d1"}},
            {{"name", "力量加值"}, {"group", "六维"}, {"value", "调整(力量)"}},
            {{"name", "体力"}, {"group", "状态"}, {"max", "力量+5"}},
            {{"name", "运动"}, {"value", "力量加值"}},
            {{"name", "备忘"}, {"hidden", true}}}},
        {"check", {{"dice", "1d20"}, {"bonus", "2d20kh1"}, {"penalty", "2d20kl1"}, {"total", "出目 + 技能"}, {"commands", {"检定"}}, {"levels", {
            {{"when", "出目 == 20"}, {"name", "大成功"}, {"grade", "critical"}, {"text", "{nick}光芒四射。"}},
            {{"when", "出目 == 1"}, {"name", "大失败"}, {"grade", "fumble"}},
            {{"when", "结果 >= 难度"}, {"name", "成功"}, {"grade", "success"}},
            {{"name", "失败"}, {"grade", "failure"}}}}}},
        {"commands", {{"add", {
            {"冲刺", {{"script", "{nick}冲刺了{敏捷 * 2}米"}, {"help", "移动双倍距离"}}},
            {"受伤", {{"script", "{% 体力 = 体力 - (arg1 ?? 1) %}{nick}剩余{体力}点体力{体力 <= 0 ? '，倒下了' : ''}"}}},
            {"抽签", {{"script", "{draw('签')}"}}},
            {"旧式", {{"output", "{运动}"}}}}},
            {"alias", {{"攻击", "ra 力量"}}}, {"disable", {"sc", "set"}}}},
        {"help", {{"借机攻击", "离开敌人时触发。"}}},
        {"entries", {{"掩体", "半身掩体提供 +2。"}}},
        {"decks", {{"签", {"上上签"}}}},
        {"sn", "{nick} HP{体力}"},
        {"texts", {{"deck.result", "【{name}】{res}"}}}};
}

} // namespace

TEST(RulePack, ParsesAttributeTableAndLegacyFields) {
    const auto rule = rp::parse({{"name", "x"}, {"check", {{"dice", "1d6"}}},
        {"attributes", {{{"name", "体力"}, {"alias", {"HP", "生命"}}, {"value", 10}}, {{"name", "躲闪"}, {"value", "敏捷/2"}}}},
        {"alias", {{"力量", {"STR"}}}}, {"defaults", {{"str", 5}, {"体力", 99}}}, {"computed", {{"躲闪", "1"}, {"负重", "力量*2"}, {"生命", "力量"}}}});
    ASSERT_FALSE(rule.coc);
    ASSERT_EQ(rule.canonical("hp").value_or(""), std::string("体力"));
    ASSERT_EQ(rule.canonical("str").value_or(""), std::string("力量"));
    ASSERT_EQ(rule.defaults.at("体力"), 10); ASSERT_EQ(rule.defaults.at("力量"), 5);   // 属性表优先于旧字段
    ASSERT_EQ(rule.derived.at("躲闪"), std::string("敏捷/2")); ASSERT_EQ(rule.derived.at("负重"), std::string("力量*2"));
    ASSERT_EQ(rule.maxima.at("体力"), std::string("力量"));
    ASSERT_EQ(rule.attributes.size(), size_t(2));
}

TEST(RulePack, MergeAndExtendsKeepWhatIsNotChanged) {
    const json base{{"name", "coc7"}, {"alias", {{"侦查", {"观察"}}}}, {"commands", {{"add", {{"a", "1"}, {"b", "2"}}}, {"disable", {"x"}}}}};
    const json house{{"name", "house"}, {"extends", "coc7"}, {"attributes", {{{"name", "侦查"}, {"value", 40}}}}, {"commands", {{"add", {{"a", nullptr}, {"c", "3"}}}, {"disable", {"y"}}}}};
    const auto merged = rp::resolve(house, [&](const std::string& name) { return name == "coc7" ? &base : nullptr; });
    const auto rule = rp::parse(merged);
    ASSERT_TRUE(rule.coc); ASSERT_EQ(rule.name, std::string("house"));
    ASSERT_EQ(rule.commands.size(), size_t(2)); ASSERT_TRUE(rule.commands.count("b") && rule.commands.count("c"));
    ASSERT_EQ(rule.disabled.size(), size_t(2)); ASSERT_EQ(rule.canonical("观察").value_or(""), std::string("侦查"));
    // 互相继承不会死循环。
    const json a{{"name", "a"}, {"extends", "b"}}, b{{"name", "b"}, {"extends", "a"}};
    ASSERT_EQ(rp::parse(rp::resolve(a, [&](const std::string& name) { return name == "a" ? &a : &b; })).name, std::string("a"));
}

TEST(RulePack, ShareCodesSurviveChatAndRejectDamage) {
    const auto code = rp::encodeShare(d20Rule());
    ASSERT_TRUE(code.starts_with("DNRULE1."));
    auto wrapped = "看看这个：" + code.substr(0, 80) + "\n " + code.substr(80) + "，很好用";
    ASSERT_TRUE(rp::decodeShare(wrapped) == std::optional<json>(d20Rule()));
    ASSERT_FALSE(rp::decodeShare(code.substr(0, code.size() / 2)).has_value());
    ASSERT_FALSE(rp::decodeShare("DNRULE1.AAAA").has_value());
    ASSERT_FALSE(rp::decodeShare("没有分享码").has_value());
    // 解压后过大的内容不接受。
    ASSERT_TRUE(rp::encodeShare({{"name", std::string(rp::kMaxPackBytes, 'a')}}).empty());
}

TEST(RulePack, ValidationNamesTheProblem) {
    const auto problems = rp::validate({{"attributes", {{{"name", "力量"}, {"alias", {"力"}}}, {{"name", "臂力"}, {"alias", {"力"}}}}},
        {"check", {{"levels", {{{"name", "成功"}}, {{"name", "失败"}}}}}}, {"commands", {{"add", {{"set", "1"}, {"a b", "2"}}}}}, {"set", {{"keys", {"有 空格"}}}}});
    const auto found = [&](const std::string& code) { return std::any_of(problems.begin(), problems.end(), [&](const auto& each) { return each.code == code; }); };
    for (const char* code : {"no_name", "alias_used", "level_unreachable", "command_protected", "command_space", "bad_key"}) ASSERT_TRUE(found(code));
    for (const auto& kind : rp::starterKinds()) {
        auto pack = rp::starter(kind, [](const std::string& key) { return key == "var_roll" ? "roll" : key == "var_skill" ? "skill" : key == "var_total" ? "total" : key == "var_dc" ? "dc" : key; });
        pack["name"] = kind;
        ASSERT_TRUE(rp::validate(pack).empty());
    }
}

TEST(RulePack, SelectingARuleOnlyAffectsThatGroup) {
    RuleFixture f({{"adventure", d20Rule()}});
    ASSERT_TRUE(has(f.run(".set list"), "adv — 冒险规则"));
    const auto selected = f.run(".set 冒险");
    ASSERT_TRUE(has(selected, "冒险规则")); ASSERT_TRUE(has(selected, "祝各位好运。")); ASSERT_TRUE(has(selected, ".help adv"));
    f.run(".st 体力8 str16 敏捷12");
    ASSERT_EQ(f.attribute("体力"), 8); ASSERT_EQ(f.attribute("力量"), 16);
    ASSERT_TRUE(f.router.aiGetAttr(f.msg, "体力") == std::optional<int>(8)); ASSERT_FALSE(f.router.aiGetAttr(f.msg, "生命值").has_value());
    ASSERT_TRUE(has(f.run(".r"), "20"));
    ASSERT_TRUE(has(f.run(".st show 力量加值"), "3"));
    // 另一个群仍是 COC7：体力是生命值的同义词，检定用 D100。
    f.group("20002");
    ASSERT_TRUE(has(f.run(".set list"), "★ coc7"));
    f.run(".st 体力9");
    ASSERT_EQ(f.attribute("生命值"), 9);
    ASSERT_TRUE(has(f.run(".ra(1) 急救"), "/30"));
    ASSERT_FALSE(has(f.run(".冲刺"), "冲刺了"));
    f.group("20001");
    ASSERT_TRUE(has(f.run(".冲刺"), "冲刺了24米"));
    ASSERT_TRUE(has(f.run(".set off"), "Call of Cthulhu 7"));
    ASSERT_FALSE(has(f.run(".冲刺"), "冲刺了"));
}

TEST(RulePack, CustomChecksUseTheRuleFormulaAndLevels) {
    RuleFixture f({{"adventure", d20Rule()}});
    f.run(".set adv"); f.run(".st 力量16 敏捷12");
    auto reply = f.run(".ra(10) 运动 13");
    ASSERT_TRUE(has(reply, "=13")); ASSERT_TRUE(has(reply, "难度 13")); ASSERT_TRUE(has(reply, "成功"));
    ASSERT_TRUE(has(f.run(".ra(10)运动 14"), "失败"));
    ASSERT_TRUE(has(f.run(".rc(9) 力量加值+1 dc13 翻墙"), "翻墙"));
    ASSERT_TRUE(has(f.run(".rc(9) 力量加值+1 dc13"), "成功"));
    reply = f.run(".ra(20) 运动 99");
    ASSERT_TRUE(has(reply, "大成功")); ASSERT_TRUE(has(reply, "光芒四射"));
    // 没有给难度时只报结果，不判断成败。
    reply = f.run(".ra(10) 运动");
    ASSERT_TRUE(has(reply, "=13")); ASSERT_FALSE(has(reply, "成功")); ASSERT_FALSE(has(reply, "失败"));
    ASSERT_TRUE(has(f.run(".ra 优势 运动"), "2d20kh1")); ASSERT_TRUE(has(f.run(".rap运动"), "2d20kl1")); ASSERT_TRUE(has(f.run(".rb 运动"), "2d20kh1"));
    ASSERT_TRUE(has(f.run(".检定(10) 运动 13"), "成功")); ASSERT_TRUE(has(f.run(".攻击"), "力量"));
    ASSERT_TRUE(has(f.run(".ra 没有这项"), "没有这项"));
    ASSERT_TRUE(has(f.run(".ra 3#运动"), "\n"));
    ASSERT_TRUE(has(f.run(".rb 运动 5"), "] + 3="));                             // 优势也写出两颗骰子
    ASSERT_TRUE(has(f.run(".hiy"), "次"));
}

TEST(RulePack, EveryStarterRollsAndJudges) {
    RuleFixture f;
    const auto word = [&](const std::string& key) { return f.i18n.tr(Locale::kZhHans, "rule.starter." + key); };
    for (const auto& kind : rp::starterKinds()) {
        auto pack = rp::starter(kind, word);
        pack["name"] = kind;
        const auto result = f.router.testRulePack(Locale::kZhHans, pack, ".ra 力量 1", {{"力量", 5}}, "希亚");
        ASSERT_TRUE(result.matched); ASSERT_EQ(result.error, std::string());
        ASSERT_TRUE(has(result.reply, "力量")); ASSERT_TRUE(has(result.reply, "成功") || has(result.reply, "失败"));
        for (const char* raw : {"技能名", "出目", "{nick", "=="}) ASSERT_TRUE(result.reply.find(raw) == std::string::npos);
        std::cout << "  " << kind << " → " << result.reply << " | " << f.router.testRulePack(Locale::kZhHans, pack, ".rb 力量", {{"力量", 5}}, "希亚").reply << std::endl;
    }
    // 英文变量名同样可用。
    auto pack = rp::starter("d20", [](const std::string& key) { return key == "var_roll" ? "roll" : key == "var_skill" ? "skill" : key == "var_total" ? "total" : key == "var_dc" ? "dc" : key; });
    pack["name"] = "d20en";
    const auto result = f.router.testRulePack(Locale::kEn, pack, ".ra(10) strength 12", {{"strength", 3}}, "Shia");
    ASSERT_TRUE(has(result.reply, "=13")); ASSERT_TRUE(has(result.reply, "success"));
}

TEST(RulePack, CommandsReadAndWriteTheCard) {
    RuleFixture f({{"adventure", d20Rule()}});
    f.run(".set adv"); f.run(".st 力量10 体力8");
    ASSERT_TRUE(has(f.run(".受伤 3"), "剩余5点体力")); ASSERT_EQ(f.attribute("体力"), 5);
    ASSERT_TRUE(has(f.run(".受伤5"), "倒下了")); ASSERT_EQ(f.attribute("体力"), 0);
    f.run(".st 体力+99"); ASSERT_EQ(f.attribute("体力"), 15); f.run(".st 体力-15"); ASSERT_EQ(f.attribute("体力"), 0);
    f.run(".受伤 -100"); ASSERT_EQ(f.attribute("体力"), 15);                     // 不超过上限
    f.run(".pc lock w"); f.run(".受伤 3"); ASSERT_EQ(f.attribute("体力"), 15);   // 锁定的卡不改写
    f.run(".pc unlock w");
    ASSERT_TRUE(has(f.run(".抽签"), "上上签")); ASSERT_TRUE(has(f.run(".draw 签"), "【签】上上签"));
    ASSERT_TRUE(has(f.run(".旧式"), "0"));                                       // 旧写法也取得到算式属性
    ASSERT_EQ(f.run(".sc 1/1d6"), std::string());                                // 停用
    ASSERT_TRUE(has(f.run(".set list"), "adv"));                                 // .set 不能停用
    ASSERT_TRUE(has(f.run(".help adv"), "移动双倍距离")); ASSERT_TRUE(has(f.run(".help 借机攻击"), "离开敌人"));
    ASSERT_TRUE(has(f.run(".rules 掩体"), "半身掩体"));
}

TEST(RulePack, MaximumsMayReferToUnrecordedAttributes) {
    RuleFixture f({{"cap", {{"name", "cap"}, {"set", {{"keys", {"cap"}}}}, {"extends", "none"},
        {"attributes", {{{"name", "力量"}, {"group", "属性"}, {"value", 10}}, {{"name", "体力上限"}, {"value", "力量*2"}, {"hidden", true}},
            {{"name", "体力"}, {"alias", {"hp"}}, {"value", "体力上限"}, {"max", "体力上限"}}}},
        {"commands", {{"add", {{"补血", {{"script", "{% hp = 体力 + 99 %}{体力}"}}}, {"升级", {{"script", "{% 体力上限 = 30; 体力 = 99 %}{hp}/{体力上限}"}}}}}}}}}});
    f.run(".set cap");
    ASSERT_EQ(f.run(".补血"), std::string("20")); ASSERT_EQ(f.attribute("体力"), 20);   // 显示与写入的都是上限
    f.run(".st clr"); ASSERT_TRUE(has(f.run(".st 体力-3"), "20")); ASSERT_EQ(f.attribute("体力"), 17);   // 从规则的数值开始扣
    f.run(".st hp+50"); ASSERT_EQ(f.attribute("体力"), 20);
    ASSERT_EQ(f.run(".升级"), std::string("30/30")); ASSERT_EQ(f.attribute("体力"), 30);
    f.run(".st 力量12 体质50"); const auto sheet = f.run(".st show");   // 与内置分组同名时合并
    ASSERT_TRUE(sheet.find("属性") != std::string::npos); ASSERT_EQ(sheet.find("属性"), sheet.rfind("属性"));
}

TEST(RulePack, SheetsNameCardsAndGenerationFollowTheRule) {
    RuleFixture f({{"adventure", d20Rule()}});
    f.run(".set adv");
    const auto built = f.run(".pc build");
    ASSERT_EQ(f.attribute("力量"), 4); ASSERT_EQ(f.attribute("敏捷"), 5); ASSERT_TRUE(has(built, "六维"));
    ASSERT_EQ(f.attribute("体质"), -999);
    f.run(".st 体力7 备忘1 侦查30");
    const auto sheet = f.run(".st show");
    ASSERT_TRUE(sheet.find("六维") < sheet.find("状态")); ASSERT_TRUE(sheet.find("力量:4") < sheet.find("敏捷:5"));
    ASSERT_TRUE(has(sheet, "体力:7/9")); ASSERT_TRUE(has(sheet, "力量加值:-3")); ASSERT_TRUE(has(sheet, "侦查:30")); ASSERT_FALSE(has(sheet, "备忘"));
    ASSERT_TRUE(has(f.run(".sn"), "HP7"));
}

TEST(RulePack, GroupChangesCanBeSharedAsACode) {
    RuleFixture f;
    f.run(".setrule def 侦查=40 闪避=敏捷/5");
    f.run(".setrule alias 侦查=瞭望，张望"); f.run(".setrule cmd 冲刺 {nick}冲刺了{敏捷/5*2}米");
    ASSERT_TRUE(has(f.run(".ra(1) 瞭望"), "/40"));
    f.run(".st 敏捷50");
    ASSERT_TRUE(has(f.run(".ra(1) 闪避"), "/10")); ASSERT_TRUE(has(f.run(".冲刺"), "冲刺了20米"));
    ASSERT_TRUE(has(f.run(".setrule"), "侦查=40")); ASSERT_TRUE(has(f.run(".setrule cmd bot 1"), "不能"));
    const auto exported = f.run(".setrule export 房规");
    const auto code = exported.substr(exported.find("DNRULE1."));
    // 另一个群导入后可以直接使用，内置的默认值仍在。
    f.group("20002");
    ASSERT_TRUE(has(f.run(".ra(1) 侦查"), "/25"));
    ASSERT_TRUE(has(f.run(".setrule import " + code), "房规"));
    ASSERT_TRUE(has(f.run(".ra(1) 瞭望"), "/40")); ASSERT_TRUE(has(f.run(".ra(1) 急救"), "/30"));
    ASSERT_TRUE(has(f.run(".setrule import 随便"), "没有识别"));
    f.run(".setrule del 侦查");
    f.run(".setrule clr"); ASSERT_TRUE(has(f.run(".ra(1) 侦查"), "/25"));
    // 普通群员只能查看与导出。
    f.msg.extra = {{"role", "member"}};
    f.run(".setrule def 侦查=99"); ASSERT_TRUE(has(f.run(".ra(1) 侦查"), "/25"));
    ASSERT_TRUE(has(f.run(".setrule export"), "DNRULE1."));
}

TEST(RulePack, PrivateChatsMaySelectARule) {
    RuleFixture f({{"adventure", d20Rule()}});
    f.msg.type = MessageType::kPrivate; f.msg.targetId = f.msg.senderId; f.msg.extra = json::object();
    ASSERT_TRUE(has(f.run(".set adv"), "私聊"));
    ASSERT_TRUE(has(f.run(".ra(10) 运动 1"), "难度 1")); ASSERT_TRUE(has(f.run(".r"), "20"));
    f.run(".set off"); ASSERT_FALSE(has(f.run(".ra(10) 急救"), "难度"));
}

TEST(RulePack, DefaultRuleAppliesToGroupsWithoutASelection) {
    RuleFixture f({{"adventure", d20Rule()}});
    f.cfg.set<std::string>("dice/default_rule", "adv");
    f.run(".st 敏捷3"); ASSERT_TRUE(has(f.run(".冲刺"), "6米")); ASSERT_TRUE(has(f.run(".r"), "20"));
    f.run(".set coc7"); ASSERT_FALSE(has(f.run(".冲刺"), "米"));
}

TEST(RulePack, LegacyPacksKeepWorkingWithoutASelection) {
    RuleFixture f({{"old", {{"name", "old"}, {"set", {{"keys", {"old"}}}}, {"alias", {{"灵感力", {"灵力"}}, {"侦查", {"力量"}}}}, {"defaults", {{"灵感力", 33}, {"急救", 99}}}}},
        {"global", {{"name", "global"}, {"defaults", {{"急救", 35}}}}}});
    ASSERT_TRUE(has(f.run(".ra(1) 灵力"), "/33"));             // 内置没有的名称照旧可用
    ASSERT_TRUE(has(f.run(".ra(1) 急救"), "/35"));             // 没有关键字的规则对所有群生效
    f.run(".st 力量50"); ASSERT_EQ(f.attribute("力量"), 50);  // 不会改变内置名称
    f.run(".set old"); ASSERT_TRUE(has(f.run(".ra(1) 急救"), "/99"));
}

TEST(RulePack, SealTemplatesBecomeSelectableRules) {
    const std::string yaml = "name: fu\nfullname: 最终物语\ntemplateVer: '1.0'\nauthors: [某人]\nsetConfig:\n  diceSides: 20\n  keys: [fu]\n  enableTip: 已切换\n"
        "alias:\n  敏捷: [dex, 灵敏]\n  体力: [hp]\ndefaults:\n  敏捷: 8\ndefaultsComputed:\n  先攻: 敏捷 + 2\nattrConfig:\n  top: [体力, 敏捷]\n  showAs:\n    体力: '{体力}/45'\n"
        "nameTemplate:\n  fu:\n    template: '{$t玩家_RAW} HP{体力}'\n    helpText: x\n";
    RuleFixture f;
    CommandRouter::reloadJsGameSystems({{"seal-fu.js", yaml}});
    ASSERT_TRUE(has(f.run(".set fu"), "已切换"));
    ASSERT_TRUE(has(f.run(".st show"), "敏捷:8"));             // 主要属性没有录入也列出
    f.run(".st hp30"); ASSERT_EQ(f.attribute("体力"), 30);
    ASSERT_EQ(f.router.aiGetAttr(f.msg, "先攻").value_or(-1), 10);
    ASSERT_TRUE(has(f.run(".st show"), "体力=30/45")); ASSERT_TRUE(has(f.run(".sn"), "HP30"));
    // 规则自带的插件指令优先于同名的内置指令，只在使用该规则的群生效。
    f.router.setRulePluginLookup([](const Message&, const std::string& word, const std::vector<std::string>& files) {
        for (const std::string name : {"rc", "set"}) if (word.starts_with(name) && files == std::vector<std::string>{"seal-fu.js"}) return name;
        return std::string();
    });
    ASSERT_EQ(f.router.rulePluginCommand(f.msg, "rcmig+ins 3"), std::string("rc mig+ins 3")); ASSERT_EQ(f.run(".rc mig+ins"), std::string());
    ASSERT_EQ(f.router.rulePluginCommand(f.msg, "rch 50"), std::string()); ASSERT_TRUE(has(f.run(".set list"), "fu"));
    f.run(".set off"); ASSERT_TRUE(has(f.run(".rc(1) 侦查50"), "/50"));
    ASSERT_FALSE(seal_rule::convert("- 1\n- 2").has_value());
}

TEST(RulePack, TestRunsDoNotTouchRealData) {
    RuleFixture f({{"adventure", d20Rule()}});
    const auto run = [&](const std::string& command) { return f.router.testRulePack(Locale::kZhHans, d20Rule(), command, {{"体力", 9}, {"力量", 16}, {"敏捷", 12}}, "希亚"); };
    auto result = run(".受伤 4");
    ASSERT_TRUE(has(result.reply, "希亚剩余5点体力")); ASSERT_EQ(result.changes.at("体力"), 5);
    ASSERT_TRUE(f.cards.getAttrs("__ruletest__", "__ruletestgrp__").empty());
    ASSERT_EQ(run(".sc").status, std::string("disabled")); ASSERT_FALSE(run(".没有").matched);
    ASSERT_TRUE(has(run(".st show").reply, "六维")); ASSERT_TRUE(has(run(".sn").reply, "HP9"));
    auto broken = d20Rule(); broken["commands"]["add"]["坏"] = {{"script", "{1 +}"}};
    result = f.router.testRulePack(Locale::kZhHans, broken, ".坏", {}, "希亚");
    ASSERT_EQ(result.status, std::string("render_fail")); ASSERT_FALSE(result.error.empty());
}

TEST(RulePack, BundlesCarryDecksPresetsAndSeparateRules) {
    RuleFixture f;
    namespace fs = std::filesystem;
    const fs::path root = "data/rulepacks/demo";
    for (const char* sub : {"rules", "decks", "card-templates"}) fs::create_directories(root / sub);
    std::ofstream(root / "pack.json") << json{{"name", "示例包"}, {"version", "2"}, {"setKeys", {"demo"}}}.dump();
    std::ofstream(root / "rules/a.json") << json{{"name", "demo"}, {"commands", {{"add", {{"甲", "甲指令"}}}}}}.dump();
    std::ofstream(root / "rules/b.json") << json{{"name", "demo-extra"}, {"defaults", {{"急救", 61}}}}.dump();
    std::ofstream(root / "rules/c.json") << json{{"name", "other"}, {"set", {{"keys", {"demo2"}}}}, {"commands", {{"add", {{"乙", "乙指令"}}}}}}.dump();
    std::ofstream(root / "card-templates/x.json") << json{{"presets", {{"demo", {{"力量", "7d1"}}}}}}.dump();
    f.reload();
    f.run(".set demo");
    ASSERT_TRUE(has(f.run(".甲"), "甲指令")); ASSERT_TRUE(has(f.run(".ra(1) 急救"), "/61")); ASSERT_FALSE(has(f.run(".乙"), "乙指令"));
    f.run(".pc build demo"); ASSERT_EQ(f.attribute("力量"), 7);
    f.run(".set demo2"); ASSERT_TRUE(has(f.run(".乙"), "乙指令"));
    ASSERT_EQ(CommandRouter::deckDirectories().size(), size_t(3));
}
