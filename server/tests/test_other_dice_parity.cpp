// 海豹与青果的指令逐项对照：两者能做到的事，这里也要能做到。
#include "parity_fixture.h"
#include "core/deck/deck_document.h"
#include "core/reply/reply_matcher.h"

namespace {

struct TableFixture : ParityFixture {
    int attribute(const std::string& name) { return cards.getAttr(msg.senderId, "20001", CharacterCardStore::canonical(name)).value_or(-1); }
    void as(const std::string& user, const std::string& name, const std::string& role = "member") {
        msg.senderId = user; msg.senderName = name; msg.extra = {{"role", role}};
    }
    void decks(std::initializer_list<std::pair<std::string, std::string>> files) {
        const auto folder = dir.path / "data" / "decks";
        std::filesystem::create_directories(folder);
        for (const auto& [name, text] : files) std::ofstream(folder / std::filesystem::path(std::u8string(name.begin(), name.end())), std::ios::binary) << text;
        deck.loadDir(u8str(folder));
    }
};

} // namespace

TEST(OtherDiceParity, CardInputAcceptsFullWidthTextAndSeparators) {
    TableFixture f;
    f.run(".st 力量：５０，敏捷＝６０、体质70；侦查 40");
    ASSERT_EQ(f.attribute("力量"), 50); ASSERT_EQ(f.attribute("敏捷"), 60);
    ASSERT_EQ(f.attribute("体质"), 70); ASSERT_EQ(f.attribute("侦查"), 40);
    f.run(".st 图书馆 30 聆听 2d1");
    ASSERT_EQ(f.attribute("图书馆使用"), 30); ASSERT_EQ(f.attribute("聆听"), 2);
    f.run(".st 力量＋5");
    ASSERT_EQ(f.attribute("力量"), 55);
    f.run(".st 备注='甲，乙：丙'");
    ASSERT_TRUE(has(f.run(".st show 备注"), "甲，乙：丙"));
    ASSERT_TRUE(has(f.run(".st del 力量 敏捷 没有这项"), "力量、敏捷"));
    ASSERT_EQ(f.attribute("力量"), -1); ASSERT_EQ(f.attribute("敏捷"), -1);
    f.run(".st rm 侦查");
    ASSERT_EQ(f.attribute("侦查"), -1);
}

TEST(OtherDiceParity, NamedCardsMayUseADash) {
    TableFixture f;
    f.run(".st 希亚-力量50 敏捷60");
    f.run(".pc tag 希亚");
    ASSERT_EQ(f.attribute("力量"), 50); ASSERT_EQ(f.attribute("敏捷"), 60);
    f.run(".st hp10 力量50"); f.run(".st hp-力量/10");      // 左边是属性时仍是增减
    ASSERT_EQ(f.attribute("生命值"), 5);
}

TEST(OtherDiceParity, HealingWorksWithoutARecordedMaximum) {
    TableFixture f;
    f.run(".st hp5"); f.run(".st hp+3");
    ASSERT_EQ(f.attribute("生命值"), 8);
    f.run(".st 体质50体型50"); f.run(".st hp+9");           // 上限为 10
    ASSERT_EQ(f.attribute("生命值"), 10);
}

TEST(OtherDiceParity, InitiativeTracksTurns) {
    TableFixture f;
    ASSERT_TRUE(has(f.run(".ri 龙+8，狼 -1，哥布林-2"), "3"));
    ASSERT_TRUE(has(f.run(".init"), "哥布林-2"));
    f.run(".init set 龙 30"); f.run(".init set 狼 20"); f.run(".init set 哥布林-2 10");
    const auto next = f.run(".init end");
    ASSERT_TRUE(has(next, "龙")); ASSERT_TRUE(has(next, "狼"));
    ASSERT_TRUE(has(f.run(".init"), "狼"));
    f.run(".init end");
    ASSERT_TRUE(has(f.run(".init end"), "2"));                // 一轮走完进入第 2 轮
    ASSERT_TRUE(has(f.run(".init del 狼 没有"), "没有"));
    ASSERT_TRUE(f.run(".init").find("狼") == std::string::npos);
    f.run(".init clr");
    ASSERT_TRUE(f.run(".init").find("龙") == std::string::npos);
}

TEST(OtherDiceParity, OpposedChecksTakeValuesDefaultsAndRolls) {
    TableFixture f;
    f.run(".st 斗殴70 闪避40");
    ASSERT_TRUE(has(f.run(".rav(60,30) 斗殴 闪避"), "60"));
    f.run(".setrav 1");
    const auto bySkill = f.run(".rav(60,30) 斗殴70 闪避40");
    f.run(".setrav 2");
    const auto byRoll = f.run(".rav(60,30) 斗殴70 闪避40");
    ASSERT_NE(bySkill, byRoll);
    ASSERT_TRUE(has(f.run(".setrav show"), f.text("setcoc.rav_rule2")));
}

TEST(OtherDiceParity, SuccessfulSkillsAreRemembered) {
    TableFixture f;
    f.run(".st 侦查100 力量100");
    ASSERT_EQ(f.run(".en list"), f.text("card.en.marks_empty"));
    for (int i = 0; i < 6; ++i) f.run(".ra 侦查");
    f.run(".ra 力量");
    const auto marks = f.run(".en list");
    ASSERT_TRUE(has(marks, "侦查")); ASSERT_TRUE(marks.find("力量") == std::string::npos);
    f.run(".st 侦查50");
    f.run(".en(100) 侦查");
    ASSERT_TRUE(f.attribute("侦查") > 50);
    ASSERT_EQ(f.run(".en list"), f.text("card.en.marks_empty"));
}

TEST(OtherDiceParity, SanityLossOptions) {
    TableFixture f;
    f.run(".st 理智60");
    f.run(".sc(90) 0/7 --half");
    ASSERT_EQ(f.attribute("理智"), 56);
    f.run(".sc(90) 0/9 --cap=2");
    ASSERT_EQ(f.attribute("理智"), 54);
    f.run(".st 克苏鲁神话60"); f.run(".mh on");               // 理智上限降为 39
    f.run(".sc(90) 0/4");
    ASSERT_EQ(f.attribute("理智"), 37);
    f.run(".st 克苏鲁神话0");                                 // 淬炼后不再失去
    f.run(".sc(90) 0/4");
    ASSERT_EQ(f.attribute("理智"), 35);
}

TEST(OtherDiceParity, DndChecksAndDamage) {
    TableFixture f;
    f.run(".set dnd");
    f.run(".st 力量18 敏捷10");
    ASSERT_TRUE(has(f.run(".rc 力量 dc1"), f.text("dnd.rc.pass", {{"dc", "1"}})));
    ASSERT_TRUE(has(f.run(".rc 力量 dc99"), f.text("dnd.rc.miss", {{"dc", "99"}})));
    const auto rounds = f.run(".rc 3#力量");
    ASSERT_EQ(std::count(rounds.begin(), rounds.end(), '\n'), 2);
    ASSERT_EQ(f.run(".rc 力量 优势").find("优势"), f.run(".rc 优势 力量").find("优势"));
    f.run(".st 感知14 熟练2 隐匿*0.5:0 洞察*:0");
    ASSERT_TRUE(has(f.run(".rc 潜行"), " +1 "));
    for (const auto* name : {"洞察", "洞悉", "Insight"}) ASSERT_TRUE(has(f.run(std::string(".rc ") + name), " +4 "));
    ASSERT_TRUE(has(f.run(".rc 察觉"), " +2 "));
    ASSERT_TRUE(has(f.run(".rc 说服"), f.text("dice.check.no_card", {{"attr", "说服"}})));   // 不取 COC 的技能初始值
    f.run(".st 魅力14");
    ASSERT_TRUE(has(f.run(".rc 说服"), " +2 "));
    f.run(".buff 说服:3");
    ASSERT_TRUE(has(f.run(".rc 说服"), " +5 "));
    f.run(".st hp10 hpmax10");
    ASSERT_TRUE(has(f.run(".st hp-12"), "陷入昏迷"));
    ASSERT_TRUE(has(f.run(".st hp-1"), "1/3"));
    f.run(".st hp+4");
    ASSERT_EQ(f.attribute("生命值"), 4); ASSERT_TRUE(f.attribute("dsfail") <= 0);
    ASSERT_TRUE(has(f.run(".st hp-14"), "当场死亡"));
    ASSERT_TRUE(has(f.run(".dndx"), "力量:"));
    f.run(".setdnd off");
    ASSERT_TRUE(has(f.run(".rc 力量"), "100"));
}

TEST(OtherDiceParity, TeamsActTogether) {
    TableFixture f;
    f.run(".nn 希亚"); f.run(".st 敏捷40 侦查50");
    f.as("10002", "丽丽"); f.run(".nn 丽丽"); f.run(".st 敏捷80 侦查60");
    f.as("10001", "希亚");
    ASSERT_TRUE(has(f.run(".team new 甲队", {"10001", "10002", "9005080"}), "2"));
    const auto sorted = f.run(".team 敏捷");
    ASSERT_TRUE(sorted.find("丽丽") < sorted.find("希亚"));
    const auto checks = f.run(".team ra 侦查");
    ASSERT_TRUE(has(checks, "希亚")); ASSERT_TRUE(has(checks, "丽丽")); ASSERT_TRUE(has(checks, "/60"));
    ASSERT_TRUE(has(f.run(".team ra侦查"), "/60"));
    ASSERT_TRUE(has(f.run(".team call 集合"), "[CQ:at,qq=10002]"));
    ASSERT_EQ(f.run(".team st 敏捷+5"), f.text("team.no_perm"));
    f.adapter->admins = {"10001"};
    f.msg.extra = {{"role", "admin"}};
    f.run(".team st 敏捷+5");
    ASSERT_EQ(f.attribute("敏捷"), 45); ASSERT_EQ(f.cards.getAttr("10002", "20001", "敏捷").value_or(0), 85);
    f.run(".team new 乙队"); ASSERT_TRUE(has(f.run(".team list"), "★乙队"));
    f.run(".team set 甲队"); f.run(".team rename 丙队"); ASSERT_TRUE(has(f.run(".team"), "丙队"));
    ASSERT_TRUE(f.run(".team rm", {"10002"}).find("丽丽") == std::string::npos);
    f.run(".team del 丙队");
    ASSERT_TRUE(f.run(".team list").find("丙队") == std::string::npos);
}

TEST(OtherDiceParity, MentionedPlayersAreNotOtherBots) {
    TableFixture f;
    f.msg.selfId = "9005080";
    f.msg.atList = {"10002"};
    for (const auto* command : {".team new 甲队", ".team rm", ".team", ".ri", ".ri +2", ".rav 侦查"}) {
        f.msg.content = command;
        ASSERT_FALSE(f.router.isForAnotherBot(f.msg));
    }
    for (const auto* command : {".rick", ".bot on", ".log new"}) {
        f.msg.content = command;
        ASSERT_TRUE(f.router.isForAnotherBot(f.msg));
    }
    ASSERT_TRUE(has(f.run(".ri +2", {"10002"}), "1D20+2"));
}

TEST(OtherDiceParity, DeckFilesInOtherFormats) {
    TableFixture f;
    f.decks({
        {"注释.json", "{ // 说明\n \"_title\": [\"示例\"], \"_author\": [\"希亚\"], /* 甲 */ \"颜色\": [\"红{$补充}\", ], \"补充\": [\"色\"], \"_export\": [\"颜色\"], }"},
        {"天气.yaml", "name: 天气牌堆\nauthor: 希亚\ncommand: 今日天气\ndefault:\n  - '{种类}'\n种类:\n  - 晴\n"},
        {"遗物.toml", "[meta]\ntitle = \"遗物\"\nauthor = \"希亚\"\n[decks]\n\"遗物\" = [\"剑{%_纹饰}\"]\n\"_纹饰\" = [\"龙纹\"]\n[\"宝石\"]\nexport = true\nvisible = true\naliases = [\"石头\"]\noptions = [\"蓝宝石\"]\n"},
    });
    ASSERT_EQ(f.run(".draw 颜色"), std::string("红色")); ASSERT_EQ(f.run(".draw 今日天气"), std::string("晴"));
    ASSERT_EQ(f.run(".draw 遗物"), std::string("剑龙纹")); ASSERT_EQ(f.run(".draw 石头"), std::string("蓝宝石"));
    const auto list = f.run(".draw list");
    ASSERT_TRUE(has(list, "颜色")); ASSERT_TRUE(list.find("补充") == std::string::npos); ASSERT_TRUE(list.find("种类") == std::string::npos);
    ASSERT_TRUE(list.find("_纹饰") == std::string::npos);
    ASSERT_TRUE(has(f.run(".draw search 宝"), "宝石"));
    const auto description = f.run(".draw desc 遗物");
    ASSERT_TRUE(has(description, "遗物.toml")); ASSERT_TRUE(has(description, "希亚"));
    ASSERT_TRUE(has(f.run(".draw keys 遗物.toml"), "石头"));
    ASSERT_EQ(f.run(".draw 3#甲/甲"), std::string("甲\n甲\n甲"));
    bool refused = false;
    try { (void)deck_files::parseDeck("空.yaml", "name: 空"); } catch (const std::runtime_error&) { refused = true; }
    ASSERT_TRUE(refused);
}

TEST(OtherDiceParity, LogsCanBeSwitchedRenamedAndInspected) {
    TableFixture f;
    f.run(".log new 甲"); f.run(".log off"); f.run(".log new 乙");
    ASSERT_TRUE(has(f.run(".log set 甲"), "乙"));
    ASSERT_TRUE(has(f.run(".log"), "甲"));
    ASSERT_TRUE(has(f.run(".log rename 丙"), "丙"));
    ASSERT_TRUE(has(f.run(".log info"), "丙"));
    ASSERT_EQ(f.run(".log rename 乙"), f.text("log.name_exists", {{"name", "乙"}}));
    ASSERT_TRUE(has(f.run(".log rename 乙 丁"), "丁"));
    ASSERT_TRUE(has(f.run(".log info 丁"), f.text("log.state_paused")));
}

TEST(OtherDiceParity, CardsMayBeChosenByNumber) {
    TableFixture f;
    f.run(".pc new 甲"); f.run(".pc new 乙"); f.run(".pc new 1");
    const auto names = f.cards.listCards(f.msg.senderId);
    f.run(".pc tag 1");
    ASSERT_EQ(f.cards.boundCard(f.msg.senderId, "20001"), std::string("1"));   // 同名的卡优先
    f.run(".pc tag 3");
    ASSERT_EQ(f.cards.boundCard(f.msg.senderId, "20001"), names.at(2));
    f.run(".pc untag all");
    ASSERT_EQ(f.cards.boundCard(f.msg.senderId, "20001"), std::string());
}

TEST(OtherDiceParity, TableDice) {
    TableFixture f;
    const auto rolled = f.run(".jsr 5#5");
    for (const auto* value : {"1", "2", "3", "4"}) ASSERT_TRUE(has(rolled, value));
    std::set<std::string> drawn;
    for (int i = 0; i < 5; ++i) drawn.insert(f.run(".drl"));
    ASSERT_EQ(drawn.size(), size_t(5));
    ASSERT_EQ(f.run(".drl"), f.text("fun.drl.finished"));
    ASSERT_TRUE(has(f.run(".jsr 7#5"), "7"));
    ASSERT_TRUE(has(f.run(".drl new 5 2#"), "D5"));
    f.run(".drl new 1 1# 签筒");
    f.run(".drlh");
    ASSERT_TRUE(has(f.last(), "签筒"));
    const auto order = f.run(".who 甲 乙 丙");
    for (const auto* name : {"甲", "乙", "丙", "3. "}) ASSERT_TRUE(has(order, name));
    ASSERT_TRUE(has(f.run(".rsr 6"), "6D6"));
    f.run(".st 知力4 检索2");
    const auto check = f.run(".ek 检索+1");
    ASSERT_TRUE(has(check, "6")); ASSERT_TRUE(has(check, "检索"));
    ASSERT_TRUE(has(f.run(".ek 5 4"), "4"));
    ASSERT_TRUE(has(f.run(".ekgen"), "运势:"));
    ASSERT_TRUE(has(f.run(".setww a6k5m6"), "a6k5m6"));
    ASSERT_TRUE(has(f.run(".setww show"), "a6k5m6"));
    ASSERT_TRUE(has(f.run(".ww 8"), "m6"));
    f.run(".setww clr");
    ASSERT_TRUE(f.run(".ww 8").find("m6") == std::string::npos);
    ASSERT_TRUE(has(f.run(".ww set a8k6m9"), "a8k6m9"));               // 海豹的写法
    ASSERT_TRUE(has(f.run(".setww"), "a8k6m9"));
    ASSERT_EQ(f.run(".setww x"), f.text("help.topic.setww"));
}

TEST(OtherDiceParity, HelpSearchReadsTheText) {
    TableFixture f;
    const auto found = f.run(".find 房规 大失败");
    ASSERT_TRUE(has(found, "setcoc"));
    ASSERT_TRUE(has(f.run(".help 房规 大失败"), "setcoc"));               // 没有这个名称时查找正文
    ASSERT_TRUE(has(f.run(".help 群管理权限"), "--page=2"));
    ASSERT_TRUE(has(f.run(".help 房规大失败查无此词"), f.text("help.unknown", {{"topic", "房规大失败查无此词"}})));
    ASSERT_TRUE(has(f.run(".help team"), ".team new"));
}

TEST(OtherDiceParity, ReplyConditions) {
    ReplyMatcher matcher;
    ASSERT_TRUE(matcher.match("今天吃什么", "什么", MatchType::kSuffix)); ASSERT_FALSE(matcher.match("什么事", "什么", MatchType::kSuffix));
    ASSERT_TRUE(matcher.match("早安呀", "早安", MatchType::kSimilar)); ASSERT_FALSE(matcher.match("晚安", "早安", MatchType::kSimilar));
    ASSERT_TRUE(matcher.match("你好呀", "3", MatchType::kLength)); ASSERT_FALSE(matcher.match("你好呀", ">=4", MatchType::kLength));
    ASSERT_TRUE(matcher.match("你好呀", "2-5", MatchType::kLength)); ASSERT_FALSE(ReplyMatcher::lengthRange("5-2").has_value());

    TableFixture f;
    ReplyRule rule;
    rule.conditions = {{MatchType::kSearch, "吃"}, {MatchType::kSearch, "喝"}, {MatchType::kExclude, "不"}, {MatchType::kLength, "<=6"}};
    rule.matchType = MatchType::kSearch; rule.matchContent = "吃"; rule.logic = "or";
    rule.results = {"好"}; rule.resultWeights = {1}; rule.replyContent = "好";
    ASSERT_TRUE(f.replies->addRule(rule) > 0);
    f.replies->loadRules();
    ASSERT_EQ(f.replies->matchMessage("一起吃饭").size(), size_t(1)); ASSERT_EQ(f.replies->matchMessage("喝茶").size(), size_t(1));
    ASSERT_EQ(f.replies->matchMessage("不吃了").size(), size_t(0)); ASSERT_EQ(f.replies->matchMessage("今天晚上一起吃饭吧").size(), size_t(0));
}
