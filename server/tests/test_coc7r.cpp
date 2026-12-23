#include "test_framework.h"
#include "core/command_router.h"
#include "storage/group_account_settings.h"
#include <numeric>

using namespace dice;
namespace {
struct CocFixture {
    std::filesystem::path dir=std::filesystem::temp_directory_path() /
        ("dicenext-coc7r-"+std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Database db;
    ConfigManager cfg{u8str(dir/"config")};
    DiceEngine engine{cfg};
    I18n i18n{u8str(std::filesystem::path(__FILE__).parent_path().parent_path()/"i18n")};
    LocaleResolver resolver{db,cfg};
    CharacterCardStore cards{db};
    CardDeck deck;
    AdapterManager adapters{db};
    CommandRouter router{db,cfg,engine,i18n,resolver,cards,deck,adapters};
    Message msg;
    CocFixture() {
        std::filesystem::create_directories(dir);
        if (!db.open(u8str(dir/"test.db")) || !i18n.load()) throw std::runtime_error("fixture init");
        cfg.resetDefault();
        CommandRouter::reloadRulePacks({u8str(std::filesystem::path(__FILE__).parent_path().parent_path()/"resources/default-data/rules")});
        msg.platform="onebot_v11"; msg.adapterId="coc-account"; msg.selfId="9000";
        msg.senderId="1000"; msg.senderName="玩家"; msg.targetId="2000"; msg.type=MessageType::kGroup;
        msg.extra={{"role","admin"}};
        setting("ruleSystem","coc7r");
    }
    ~CocFixture() { CommandRouter::reloadRulePacks({}); db.close(); std::error_code ec; std::filesystem::remove_all(dir,ec); }
    void setting(const std::string& key,const std::string& value) {
        setAccountGroupSetting(*db.getStorage(),msg.adapterId,msg.platform,msg.targetId,msg.targetId,key,value);
    }
    std::string run(const std::string& content) { msg.content=content; return router.handleMessage(msg,Locale::kZhHans); }
    void set(const std::string& key,int value,const std::string& user="1000") { cards.setAttr(user,msg.targetId,key,value); }
    int get(const std::string& key) { return cards.getAttr(msg.senderId,msg.targetId,key).value_or(-999); }
    json data() { return cards.snapshot(msg.senderId,cards.boundCard(msg.senderId,msg.targetId))->data; }
    void stats() { set("POW",50); set("INT",50); set("SAN",50); set("APP",60); }
    json state() {
        const auto d=data();
        if (!d.contains("__meta") || !d["__meta"].contains("coc7r")) return json::object();
        return d["__meta"]["coc7r"].value(json::array({msg.platform,msg.adapterId,msg.targetId}).dump(),json::object());
    }
};
}
TEST(Coc7Sanity, LossBoundariesAndCustomReplies) {
    CocFixture f; f.setting("ruleSystem", "coc7"); f.set("SAN", 60);
    f.i18n.setOverride(Locale::kZhHans, "card.sc.result", "CUSTOM:{loss}/{final}");
    const auto four = f.run(".sc 4/4");
    ASSERT_TRUE(four.find("CUSTOM:4/56") != std::string::npos);
    ASSERT_TRUE(four.find("智力检定") == std::string::npos);
    const auto five = f.run(".sc 5/5");
    ASSERT_TRUE(five.find("CUSTOM:5/51") != std::string::npos);
    ASSERT_TRUE(five.find("需要智力检定") != std::string::npos);
    ASSERT_EQ(f.get("SAN"), 51);
    ASSERT_TRUE(f.run(".sc show").find("未开启") != std::string::npos);
    f.set("SAN", 3);
    const auto zero = f.run(".sc 10/10");
    ASSERT_TRUE(zero.find("CUSTOM:3/0") != std::string::npos);
    ASSERT_TRUE(zero.find("永久疯狂") != std::string::npos);
    ASSERT_TRUE(zero.find("智力检定") == std::string::npos);
    ASSERT_EQ(f.get("SAN"), 0);
    ASSERT_TRUE(f.run(".sc 1/1").find("永久疯狂") != std::string::npos);
}
TEST(Coc7Sanity, IntRollMatchesPrintedResultAndIgnoresHouseRule) {
    CocFixture f; f.setting("ruleSystem", "coc7"); f.run(".setcoc 3"); f.set("INT", 50);
    for (int i = 0; i < 12; ++i) {
        f.set("SAN", 90);
        const auto reply = f.run(".sc 5/5");
        std::smatch match;
        ASSERT_TRUE(std::regex_search(reply, match, std::regex("智力检定：1D100=([0-9]+)/50")));
        const int rolled = std::stoi(match[1].str());
        if (rolled <= 50) {
            ASSERT_TRUE(std::regex_search(reply, match, std::regex("成功，临时疯狂 ([0-9]+) 小时")));
            const int hours = std::stoi(match[1].str());
            ASSERT_TRUE(hours >= 1 && hours <= 10);
        } else ASSERT_TRUE(reply.find("失败，本次未陷入临时疯狂") != std::string::npos);
        ASSERT_EQ(f.get("SAN"), 85);
    }
}
TEST(Coc7Sanity, ExplicitSanAndInvalidLossDoNotChangeCard) {
    CocFixture f; f.setting("ruleSystem", "coc7"); f.stats(); f.run(".sc day");
    const auto before = f.data();
    const auto calc = f.run(".sc 5/5 70");
    ASSERT_TRUE(calc.find("需要智力检定") != std::string::npos);
    ASSERT_TRUE(f.data() == before);
    ASSERT_TRUE(f.run(".sc 50/50 50").find("永久疯狂") != std::string::npos);
    ASSERT_TRUE(f.data() == before);
    for (const auto* command : {".sc -1/-1", ".sc nonsense/nonsense", ".sc 1/1 rubbish",
                               ".sc 1/1 99999999999999999999"}) {
        f.run(command);
        ASSERT_TRUE(f.data() == before);
    }
    f.cards.lockCardByName(f.msg.senderId, f.cards.boundCard(f.msg.senderId, f.msg.targetId), "w");
    const auto locked = f.data();
    f.run(".sc 5/5"); f.run(".sc day"); f.run(".sc day off");
    ASSERT_TRUE(f.data() == locked);
}
TEST(Coc7Sanity, GameDayAccumulatesAcrossChecksAndManualRecovery) {
    CocFixture f; f.setting("ruleSystem", "coc7"); f.set("SAN", 51);
    ASSERT_TRUE(f.run(".sc day").find("10 点") != std::string::npos);
    for (int i = 0; i < 2; ++i) ASSERT_TRUE(f.run(".sc 4/4").find("不定性疯狂") == std::string::npos);
    f.set("SAN", 60); // Recovery does not subtract from the day's gross losses.
    ASSERT_TRUE(f.run(".sc 1/1").find("不定性疯狂") == std::string::npos);
    const auto result = f.run(".sc 1/1");
    ASSERT_TRUE(result.find("累计损失 10") != std::string::npos);
    ASSERT_TRUE(result.find("不定性疯狂") != std::string::npos);
    ASSERT_TRUE(result.find("智力检定：") == std::string::npos);
    ASSERT_TRUE(f.run(".sc show").find("累计 .sc 损失 10") != std::string::npos);
    // The stored baseline, not the current SAN or POW, determines the threshold.
    ASSERT_TRUE(f.run(".sc show").find("日初 SAN 51") != std::string::npos);
    f.run(".sc day");
    ASSERT_TRUE(f.run(".sc show").find("累计 .sc 损失 0") != std::string::npos);
    f.run(".sc day off");
    ASSERT_TRUE(f.run(".sc show").find("未开启") != std::string::npos);
}
TEST(Coc7Sanity, StateIsIsolatedAndPersistsWithTheCard) {
    CocFixture f; f.setting("ruleSystem", "coc7"); f.set("POW", 50);
    f.run(".sc day"); f.run(".sc 2/2");
    ASSERT_EQ(f.get("SAN"), 48); // POW fallback materializes SAN atomically.
    const auto scope = json::array({f.msg.platform, f.msg.adapterId, f.msg.targetId}).dump();
    ASSERT_EQ(f.data()["__meta"]["coc7SanityDays"][scope]["loss"].get<int>(), 2);
    const auto originalAdapter = f.msg.adapterId;
    f.msg.adapterId = "other-account"; f.setting("ruleSystem", "coc7");
    ASSERT_TRUE(f.run(".sc show").find("未开启") != std::string::npos);
    f.msg.adapterId = originalAdapter;
    ASSERT_TRUE(f.run(".sc show").find("累计 .sc 损失 2") != std::string::npos);
    f.cards.createCard(f.msg.senderId, "other-card");
    f.cards.bindCard(f.msg.senderId, f.msg.targetId, "other-card"); f.set("SAN", 70);
    ASSERT_TRUE(f.run(".sc show").find("未开启") != std::string::npos);
    f.cards.bindCard(f.msg.senderId, f.msg.targetId, "");
    CharacterCardStore reopened(f.db);
    const auto snapshot = reopened.snapshot(f.msg.senderId, "");
    ASSERT_TRUE(snapshot.has_value());
    ASSERT_EQ(snapshot->data["__meta"]["coc7SanityDays"][scope]["loss"].get<int>(), 2);
    f.setting("ruleSystem", "coc7r");
    ASSERT_TRUE(f.run(".sc day").find("coc7r") != std::string::npos);
    ASSERT_TRUE(f.state().empty());
}
TEST(Coc7Sanity, LowSanAndLegacyRepliesKeepWarnings) {
    CocFixture f; f.setting("ruleSystem", "coc7"); f.set("SAN", 4);
    ASSERT_TRUE(f.run(".sc day").find("1 点") != std::string::npos);
    ASSERT_TRUE(f.run(".sc 0/0").find("不定性疯狂") == std::string::npos);
    ASSERT_TRUE(f.run(".sc 1/1").find("不定性疯狂") != std::string::npos);
    f.i18n.setOverride(Locale::kZhHans, "dice.compat.sanity.result", "LEGACY:{final}");
    auto result = f.run(".sc 3/3");
    ASSERT_TRUE(result.find("LEGACY:0") != std::string::npos);
    ASSERT_TRUE(result.find("永久疯狂") != std::string::npos);
    ASSERT_TRUE(result.find("不定性疯狂") == std::string::npos);
    ASSERT_TRUE(result.find("智力检定") == std::string::npos);
    f.set("SAN", 60); f.run(".sc day off");
    for (const auto* grade : {"critical", "extreme", "hard", "regular", "failure", "fumble"})
        f.i18n.setOverride(Locale::kZhHans, std::string("dice.outcome.sanity.") + grade, "GRADED:{final}");
    result = f.run(".sc 5/5");
    ASSERT_TRUE(result.find("GRADED:55") != std::string::npos);
    ASSERT_TRUE(result.find("需要智力检定") != std::string::npos);
}
TEST(Coc7r, AttributeArraysAndMovementBoundaries) {
    for (const auto& a:coc7r::arrays()) {
        ASSERT_EQ(std::accumulate(a.begin(),a.end(),0),480);
        for (int v:a) ASSERT_TRUE(v>=30 && v<=90);
    }
    ASSERT_EQ(coc7r::movement(50,50,50),7);
    ASSERT_EQ(coc7r::movement(51,50,50),8);
    ASSERT_EQ(coc7r::movement(51,51,50),9);
    for (int age=40;age<=80;age+=10) ASSERT_EQ(coc7r::movement(51,51,50,age),9-(age-30)/10);
}
TEST(Coc7r, CostBoundsAndMalformedInput) {
    for (const auto* s:{"0","1","d4","2D6+2","2d4-1","1d4+1d6"}) ASSERT_TRUE(coc7r::cost(s).has_value());
    ASSERT_EQ(coc7r::cost("2d4-1")->minimum,1);
    ASSERT_EQ(coc7r::cost("2d4-1")->maximum,7);
    ASSERT_EQ(coc7r::cost("1d4+1d6")->maximum,10);
    ASSERT_EQ(coc7r::cost(coc7r::reassureFailureCost)->maximum,4);
    for (const auto* s:{"","-1","1-2","1d0","101d6","1d10001","999999999999999999","1+","1--2","1d6/2","0/1","d"}) ASSERT_FALSE(coc7r::cost(s).has_value());
}
TEST(Coc7r, OptionalSkillBasesAndSpecialtyFloor) {
    const std::map<std::string,int> values={{"敏捷",65},{"力量",70},{"教育",60},{"外貌",55},{"斗殴",80},{"手枪",70},{"斧",10}};
    auto lookup=[&](const std::string& k)->std::optional<int> {auto i=values.find(k);return i==values.end()?std::nullopt:std::optional<int>(i->second);};
    ASSERT_EQ(*coc7r::base("安抚",lookup,false),11);
    ASSERT_EQ(*coc7r::base("急救",lookup,true),30);
    ASSERT_EQ(*coc7r::base("斗殴",lookup,true),35);
    ASSERT_EQ(*coc7r::base("宗教:道教",lookup,false),10);
    ASSERT_FALSE(coc7r::base("宗教",lookup,false).has_value());
    ASSERT_FALSE(coc7r::base("冲锋枪",lookup,false).has_value());
    ASSERT_EQ(*coc7r::value("斧",lookup,false,false),10);
    ASSERT_EQ(*coc7r::value("斧",lookup,false,true),40);
    ASSERT_EQ(*coc7r::value("步枪/霰弹枪",lookup,false,true),35);
}
TEST(Coc7r, SanityFiveTenAndFifthBoundaries) {
    coc7r::SanityState state;
    for (int loss=0;loss<=12;++loss) {
        auto out=coc7r::loseSanity(state,60,loss,51,true);
        ASSERT_EQ(out.intRequired,loss>=5);
        ASSERT_EQ(out.newChanged,loss>=10); // Fifth POW value rounds down.
    }
    state.changed=true;
    ASSERT_FALSE(coc7r::loseSanity(state,60,9,50,true).newShock);
    ASSERT_TRUE(coc7r::loseSanity(state,60,10,50,true).newShock);
    state.shock=true;
    auto immune=coc7r::loseSanity(state,60,30,50,true);
    ASSERT_EQ(immune.loss,0); ASSERT_EQ(immune.remaining,60);
    state={}; auto lost=coc7r::loseSanity(state,3,100,50,true);
    ASSERT_EQ(lost.loss,3); ASSERT_TRUE(lost.lost); ASSERT_FALSE(lost.newShock);
    auto failedInt=coc7r::loseSanity(state,60,6,50,false);
    ASSERT_FALSE(failedInt.newShock); ASSERT_EQ(failedInt.state.chapterLoss,6);
}
TEST(Coc7r, SafeStateParsingAndRealityProtection) {
    ASSERT_EQ(coc7r::sanityState(json{{"chapterLoss","bad"},{"shock",1}}).chapterLoss,0);
    ASSERT_FALSE(coc7r::sanityState(json{{"shock",1}}).shock);
    coc7r::SanityState state; state.realityProtected=true;
    ASSERT_TRUE(coc7r::loseSanity(state,50,0,50).state.realityProtected);
    ASSERT_FALSE(coc7r::loseSanity(state,50,1,50).state.realityProtected);
}
TEST(Coc7r, ChaseBoundaries) {
    auto a=coc7r::chase(1,2,false,1); ASSERT_TRUE(a.out); ASSERT_EQ(a.location,2);
    auto b=coc7r::chase(7,2,false,6); ASSERT_FALSE(b.out); ASSERT_EQ(b.location,3); ASSERT_EQ(b.mvp,1);
    ASSERT_TRUE(coc7r::chase(9,2,false,0,true).out);
}
TEST(Coc7r, ActivationAndNoGlobalAliasLeak) {
    CocFixture f; f.stats(); f.set("取悦",80);
    const auto before=f.data();
    ASSERT_TRUE(f.run(".setcoc7r").find("Keeper Companion")!=std::string::npos);
    ASSERT_TRUE(f.run(".st show 取悦").find("10")!=std::string::npos);
    ASSERT_TRUE(f.data()==before);
    ASSERT_TRUE(f.run(".set coc7").find("Call of Cthulhu")!=std::string::npos);
    ASSERT_TRUE(f.run(".st show 取悦").find("80")!=std::string::npos);
    ASSERT_EQ(CharacterCardStore::canonical("取悦"),std::string("取悦"));
}

TEST(CheckRegression62, SwitchingFromDndStoresAndChecksTheCocCard) {
    CocFixture f;
    f.setting("ruleSystem", "");
    f.run(".setdnd on");
    f.run(".pc type coc7r");
    f.run(".st 侦查50 力量50");
    ASSERT_EQ(f.get("侦查"), 50);
    for (const auto* verb : {".ra", ".rc"}) {
        for (const auto& [suffix, expected] : std::vector<std::pair<std::string, int>>{
                 {"侦查", 50}, {"侦查-20", 30}, {"侦查+20", 70}, {"力量-5", 45}}) {
            const auto reply = f.run(std::string(verb) + "(90)" + suffix);
            ASSERT_TRUE(reply.find("90/" + std::to_string(expected)) != std::string::npos);
            ASSERT_TRUE(reply.find("1d20") == std::string::npos);
        }
    }
    ASSERT_EQ(f.get("侦查"), 50); // Temporary modifiers never change the card.
    ASSERT_EQ(f.get("力量"), 50);
    f.run(".setdnd on");
    f.run(".st 力量18");
    ASSERT_TRUE(f.run(".rc力量-5").find(" -1 = ") != std::string::npos);
    f.run(".setcoc 3");
    ASSERT_TRUE(f.run(".rc(90)力量").find("90/18") != std::string::npos);
}

TEST(CheckRegression62, ExistingMixedSettingsAndDefaultChecksUseD100) {
    CocFixture f;
    f.setting("dndMode", "1"); // Stored by an older release before selecting coc7r.
    f.run(".st 侦查50");
    ASSERT_EQ(f.get("侦查"), 50);
    ASSERT_TRUE(f.run(".rc(90)侦查-20").find("90/30") != std::string::npos);
    f.setting("ruleSystem", ""); f.setting("dndMode", "");
    ASSERT_TRUE(f.run(".rc(90)侦查+20").find("90/70") != std::string::npos);
    f.msg.adapterId = "another-bot";
    ASSERT_TRUE(f.run(".rc(90)侦查").find("90/50") != std::string::npos);
}

TEST(CheckRegression62, ModifiedChecksUseLinkedAttributesAndExplicitZero) {
    CocFixture f;
    f.run(".set coc7");
    f.run(".st 力量50 &侦查=力量");
    ASSERT_TRUE(f.run(".ra(90)侦查").find("90/50") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(90)侦查-20").find("90/30") != std::string::npos);
    f.run(".st 侦查0");
    ASSERT_TRUE(f.run(".ra(90)侦查+20").find("90/20") != std::string::npos);
}

TEST(CheckRegression62, OfficialRecheckKeepsModifiersReasonsAndConfiguredPrefix) {
    CocFixture f;
    f.cfg.set<json>("dice/command_prefixes", json::array({"/"}));
    f.i18n.setOverride(Locale::kZhHans, "dnd.rc.result",
        "**{nick}** 的{attr}检定\n> `{roll} {mod} = {total}`\n[[action:再次检定|{command}]]",
        ContentFormat::kMarkdown);
    f.i18n.setOverride(Locale::kZhHans, "dice.check.result",
        "**{nick}** 的{attr}检定\n> `{roll}/{rate}` **{level}**\n[[action:再次检定|{command}]]",
        ContentFormat::kMarkdown);
    f.i18n.setOverride(Locale::kZhHans, "dice.check.result_reason",
        "**{nick}** 为「{reason}」进行{attr}检定\n> `{roll}/{rate}` **{level}**\n[[action:再次检定|{command}]]",
        ContentFormat::kMarkdown);
    f.run("/setdnd on");
    f.run("/st 力量18");
    const std::string command = "/rc 优势力量-5 打开门";
    I18n::beginOutboundCapture(ContentFormat::kMarkdown, PresentationStyle::kVisual);
    const auto reply = f.run(command);
    I18n::endOutboundCapture();
    const auto expanded = presentation::expandComponents(reply, PresentationStyle::kVisual, ContentFormat::kMarkdown);
    ASSERT_EQ(expanded.actions.size(), size_t(1));
    ASSERT_EQ(expanded.actions[0].text, command);
    const auto result = f.run(expanded.actions[0].text);
    ASSERT_TRUE(result.find(" -1 = ") != std::string::npos);
    f.run("/pc type coc7r");
    f.run("/st 侦查50");
    I18n::beginOutboundCapture(ContentFormat::kMarkdown, PresentationStyle::kVisual);
    const auto check = f.run("/rc(90)侦查-20 搜索房间");
    I18n::endOutboundCapture();
    const auto coc = presentation::expandComponents(check, PresentationStyle::kVisual, ContentFormat::kMarkdown);
    ASSERT_EQ(coc.actions.size(), size_t(1));
    ASSERT_EQ(coc.actions[0].text, "/rc(90)侦查-20 搜索房间");
    ASSERT_TRUE(f.run(coc.actions[0].text).find("90/30") != std::string::npos);
}

TEST(CheckRegression62, DefaultVisualRepliesHaveNoAgainActions) {
    CocFixture f;
    I18n::beginOutboundCapture(ContentFormat::kMarkdown, PresentationStyle::kVisual);
    const auto roll = f.run(".r 1d100");
    I18n::endOutboundCapture();
    const auto rollView = presentation::expandComponents(roll, PresentationStyle::kVisual, ContentFormat::kMarkdown);
    ASSERT_TRUE(rollView.actions.empty());
    ASSERT_TRUE(roll.find("再次") == std::string::npos);
    f.run(".st 侦查50");
    I18n::beginOutboundCapture(ContentFormat::kMarkdown, PresentationStyle::kVisual);
    const auto check = f.run(".ra(90)侦查");
    I18n::endOutboundCapture();
    const auto checkView = presentation::expandComponents(check, PresentationStyle::kVisual, ContentFormat::kMarkdown);
    ASSERT_TRUE(checkView.actions.empty());
    ASSERT_TRUE(check.find("再次") == std::string::npos);
}
TEST(Coc7r, ProfileInputAliasesAndUnknownSkillIsolation) {
    CocFixture f; f.stats();
    f.run(".st 取悦55"); ASSERT_EQ(f.get("说服"),55);
    ASSERT_EQ(f.get("取悦"),-999);
    ASSERT_TRUE(f.run(".st show 安抚").find("12")!=std::string::npos);
    ASSERT_TRUE(f.run(".ra 冲锋枪").find("冲锋枪")!=std::string::npos);
    ASSERT_TRUE(f.run(".rb SAN").find("不能使用")!=std::string::npos);
}
TEST(Coc7r, StatusAndReassuranceUseTheMentionedName) {
    CocFixture f;
    f.stats();
    f.msg.extra["card"] = "幸久";
    f.msg.addMention("3000", "阿澈");
    f.set("POW",65,"3000"); f.set("INT",66,"3000"); f.set("SAN",60,"3000");
    for (const char* cmd : {".c7r show", ".coc7r status", ".c7r reassure"}) {
        const auto text = f.run(cmd);
        ASSERT_TRUE(text.find("阿澈") != std::string::npos);
        ASSERT_TRUE(text.find("3000") == std::string::npos && text.find("幸久") == std::string::npos);
    }
}
TEST(Coc7r, GroupAccountOptionsDoNotLeak) {
    CocFixture f; f.set("DEX",60); f.set("斗殴",80); f.set("斧",10);
    f.run(".coc7r options specialties on");
    ASSERT_TRUE(f.run(".st show 斧").find("40")!=std::string::npos);
    f.msg.adapterId="second-account"; f.setting("ruleSystem","coc7r");
    ASSERT_TRUE(f.run(".st show 斧").find("10")!=std::string::npos);
    f.msg.targetId="other-group"; f.setting("ruleSystem","coc7r");
    ASSERT_TRUE(f.run(".coc7r options").find("specialties=off")!=std::string::npos);
}
TEST(Coc7r, NonAdminCannotActivateOrChangeOptions) {
    CocFixture f; f.msg.extra={{"role","member"}};
    ASSERT_EQ(f.run(".coc7r options bases on"),f.i18n.tr(Locale::kZhHans,"fun.set.no_perm"));
    ASSERT_EQ(f.run(".set coc7"),f.i18n.tr(Locale::kZhHans,"fun.set.no_perm"));
    ASSERT_EQ(f.run(".coc7r reassure 2001"),f.i18n.tr(Locale::kZhHans,"gate.no_perm"));
}
TEST(Coc7r, ExplicitSanAndInvalidArgumentsNeverWriteCard) {
    CocFixture f; f.stats(); const auto before=f.data();
    for (const auto* cmd:{".sc 0/1 40",".sc 0/0 50 mythos",".sc 0/1 wrong",".scb 0/1",".sc 0/1 40 50",
                         ".sc -1/1",".sc 0/999999999999",".coc7r loss -1"})
        ASSERT_TRUE(!f.run(cmd).empty());
    ASSERT_TRUE(f.data()==before);
}
TEST(Coc7r, ChapterSleepAndChangedHaveDifferentLifetimes) {
    CocFixture f; f.stats();
    for (int i=0;i<10;++i) f.run(".coc7r loss 1");
    ASSERT_EQ(f.get("SAN"),40); ASSERT_TRUE(f.state().at("changed").get<bool>());
    ASSERT_TRUE(f.run(".coc7r end").find("sleep")!=std::string::npos);
    f.run(".coc7r end sleep"); ASSERT_TRUE(f.state().at("changed").get<bool>());
    f.run(".coc7r end chapter"); ASSERT_TRUE(f.state().at("changed").get<bool>());
    ASSERT_EQ(f.state().at("chapterLoss").get<int>(),0);
    f.run(".coc7r end changed"); ASSERT_FALSE(f.state().at("changed").get<bool>());
}
TEST(Coc7r, LockedAndStaleCardsCannotBeUpdated) {
    CocFixture f; f.stats();
    auto snapshot=*f.cards.snapshot("1000",""); auto updated=snapshot.data; updated["理智"]=12;
    f.set("INT",60);
    ASSERT_FALSE(f.cards.replaceSnapshot("1000",snapshot,updated)); ASSERT_EQ(f.get("SAN"),50);
    f.cards.lockCard("1000","2000","w"); const auto before=f.data();
    ASSERT_TRUE(f.run(".sc 1/1").find("锁")!=std::string::npos);
    ASSERT_TRUE(f.run(".coc7r loss 1").find("锁")!=std::string::npos);
    ASSERT_TRUE(f.run(".en 侦查50").find("锁")!=std::string::npos);
    ASSERT_TRUE(f.data()==before);
}
TEST(Coc7r, StateSurvivesRenameAndStoreRecreation) {
    CocFixture f; f.cards.createCard("1000","Alice"); f.cards.bindCard("1000","2000","Alice"); f.stats();
    f.run(".coc7r loss 1");
    ASSERT_TRUE(f.cards.renameCard("1000","Alice","Bob"));
    ASSERT_EQ(f.state().at("chapterLoss").get<int>(),1);
    CharacterCardStore reopened(f.db);
    auto card=reopened.snapshot("1000","Bob");
    ASSERT_TRUE(card && card->data["__meta"]["coc7r"].is_object());
    f.cards.createCard("1000","Another"); f.cards.bindCard("1000","2000","Another"); f.stats();
    ASSERT_TRUE(f.state().empty());
}
TEST(Coc7r, MythosRequiresConfirmedSourceAndCannotBeRepeated) {
    CocFixture f; f.stats(); f.set("POW",5);
    f.run(".coc7r loss 1 mythos");
    ASSERT_EQ(f.state().at("mythosPending").get<int>(),1);
    f.run(".coc7r mythos first"); ASSERT_EQ(f.get("CM"),5);
    const auto before=f.data();
    f.run(".coc7r mythos first"); ASSERT_TRUE(f.data()==before);
}
TEST(Coc7r, CharacterGenerationIsNonDestructive) {
    CocFixture f; f.stats(); const auto before=f.data();
    for (const auto* cmd:{".coc7r",".c7r array 1",".coc7r array 10",".coc",".pc build",".coc7r ri"})
        ASSERT_TRUE(!f.run(cmd).empty());
    ASSERT_TRUE(f.data()==before);
    ASSERT_TRUE(f.run(".coc7").find("coc7r")==std::string::npos);
}
TEST(Coc7r, ReassureSelfAndMissingTargetAreSafe) {
    CocFixture f; f.stats(); const auto before=f.data();
    ASSERT_TRUE(f.run(".coc7r reassure 1000").find("自己")!=std::string::npos);
    ASSERT_TRUE(f.run(".coc7r reassure 9999").find("缺少")!=std::string::npos);
    ASSERT_TRUE(f.data()==before);
}
TEST(Coc7r, AutoCardStartsSanityAtPow) {
    // p.85: starting SAN equals POW; 99−Mythos is only the ceiling.
    CocFixture f;
    f.run(".st 力量60 体质60 体型50 意志55 智力70");
    ASSERT_EQ(f.get("理智"),55);
    f.run(".st 意志65");                 // POW does not drive the SAN ceiling
    ASSERT_EQ(f.get("理智"),55);
    f.msg.senderId="1002"; f.set("POW",60,"1002"); f.set("INT",50,"1002");
    f.run(".sc 0/0");                     // no SAN on the card yet → checks against POW
    ASSERT_EQ(f.get("理智"),60);
}
TEST(Coc7r, CoreAutoCardStartsSanityAtPow) {
    // Original Dice! COC7 template: 理智=&意志. 99−Mythos is only a ceiling.
    CocFixture f; f.setting("ruleSystem","coc7");
    f.run(".st 体质60 体型50");
    ASSERT_EQ(f.get("理智"),-999);       // no POW yet → nothing to derive
    f.run(".st 意志55");
    ASSERT_EQ(f.get("理智"),55);
    f.run(".st 克苏鲁神话10");             // ceiling 89: SAN 55 untouched
    ASSERT_EQ(f.get("理智"),55);
    f.set("SAN",95);
    f.run(".st 克苏鲁神话20");             // ceiling 79: only the excess is cut
    ASSERT_EQ(f.get("理智"),79);
    f.msg.senderId="1001"; f.set("POW",60,"1001");
    f.run(".sc 0/0");
    ASSERT_EQ(f.get("理智"),60);
}
TEST(Coc7r, ReassureAcceptsMentionedTarget) {
    // Adapters strip the @ segment from the text; the target arrives in atList.
    CocFixture f; f.stats();
    for (auto [k,v]:{std::pair{"POW",50},{"INT",50},{"SAN",40}}) f.set(k,v,"2001");
    f.msg.atList={"2001"};
    ASSERT_TRUE(f.run(".coc7r reassure").find("2001")!=std::string::npos);
    ASSERT_TRUE(f.run(".coc7r reassure push").find("2001")!=std::string::npos);
    ASSERT_TRUE(f.run(".coc7r reassure later").find("reassure")!=std::string::npos);
    f.msg.atList={"1000"};
    ASSERT_TRUE(f.run(".coc7r reassure").find("自己")!=std::string::npos);
}
TEST(Coc7r, CoreHouseRuleIsRestoredWhenSwitchingBack) {
    CocFixture f; f.setting("cocRule","3");
    ASSERT_TRUE(f.run(".setcoc show").find("规则0")!=std::string::npos);
    f.run(".setcoc 2"); f.run(".set coc7");
    ASSERT_TRUE(f.run(".setcoc show").find("规则3")!=std::string::npos);
    f.run(".set coc7r"); ASSERT_TRUE(f.run(".setcoc show").find("规则2")!=std::string::npos);
}
TEST(Coc7r, AllLocalesResolveProfileMessages) {
    CocFixture f; f.stats();
    for (auto loc:{Locale::kZhHans,Locale::kZhHant,Locale::kEn,Locale::kJa}) {
        f.msg.content=".coc7r help"; auto out=f.router.handleMessage(f.msg,loc);
        ASSERT_TRUE(out.size()>200); ASSERT_TRUE(out!="coc7r.help");
    }
}
TEST(Coc7r, SkillChecksKeepStandardThresholdsAndAliases) {
    CocFixture f; f.stats(); f.set("说服",60);
    for (int n=1;n<=100;++n) {
        auto a=f.run(".ra("+std::to_string(n)+") 说服");
        auto b=f.run(".ra("+std::to_string(n)+") 取悦");
        ASSERT_TRUE(!a.empty() && !b.empty());
        ASSERT_TRUE(a.find("60")!=std::string::npos && b.find("60")!=std::string::npos);
        const auto key=n==1?"dice.level.critical":n==100?"dice.level.fumble":n<=12?"dice.level.extreme":
            n<=30?"dice.level.hard":n<=60?"dice.level.regular":"dice.level.failure";
        const auto level=f.i18n.tr(Locale::kZhHans,key);
        ASSERT_TRUE(a.find(level)!=std::string::npos && b.find(level)!=std::string::npos);
    }
}

TEST(Coc7r, StSanityRespectsCapAndKeepsChapterLoss) {
    // p.86: SAN never rises above 99 − Cthulhu Mythos; awards go through .st.
    CocFixture f; f.stats(); f.set("CM",47);
    f.run(".coc7r loss 1"); f.run(".st 理智+100");
    ASSERT_EQ(f.get("SAN"),52); ASSERT_EQ(f.state().at("chapterLoss").get<int>(),1);
    f.run(".coc7r options sanity off"); f.run(".st 理智+100");
    ASSERT_EQ(f.get("SAN"),152);         // core CoC7 keeps its existing .st behavior
}
TEST(Coc7r, EveryModuleIsAnIndependentOption) {
    // Introduction p.5: each revised rule is adopted separately.
    for (const auto* key:{"creation","skills","movement","sanity"}) ASSERT_TRUE(coc7r::optionDefault(key));
    for (const auto* key:{"bases","specialties","take5"}) ASSERT_FALSE(coc7r::optionDefault(key));
    ASSERT_FALSE(coc7r::isOption("fire"));
    CocFixture f; f.stats(); f.set("STR",60); f.set("DEX",65); f.set("SIZ",50);
    const auto listing=f.run(".coc7r options");
    for (const auto* entry:{"creation=on","skills=on","movement=on","sanity=on","bases=off","specialties=off","take5=off"})
        ASSERT_TRUE(listing.find(entry)!=std::string::npos);
    ASSERT_TRUE(f.run(".coc").find("coc7r")!=std::string::npos);
    f.run(".coc7r options creation off");
    ASSERT_TRUE(f.run(".coc").find("coc7r")==std::string::npos);
    f.run(".coc7r options skills off");
    f.run(".st 取悦55"); ASSERT_EQ(f.get("取悦"),55); ASSERT_EQ(f.get("说服"),-999);
    ASSERT_TRUE(f.run(".coc7r migrate").find("skills")!=std::string::npos);
    ASSERT_TRUE(f.run(".coc7r mov").find("MOV=9")!=std::string::npos);   // movement stays on
    f.run(".coc7r options movement off");
    ASSERT_TRUE(f.run(".coc7r mov").find("movement")!=std::string::npos);
    f.run(".coc7r options sanity off");
    ASSERT_TRUE(f.run(".coc7r loss 1").find("sanity")!=std::string::npos);
    f.run(".sc 1/1"); ASSERT_TRUE(f.state().empty());                     // core .sc keeps no chapter state
    ASSERT_EQ(f.get("SAN"),49);
    ASSERT_TRUE(f.run(".coc7r options sanity maybe").find("creation")!=std::string::npos);
}
TEST(Coc7r, RealityCheckRunsThroughSc) {
    CocFixture f; f.stats();
    auto out=f.run(".sc reality");
    ASSERT_TRUE(out.find("现实检定")!=std::string::npos);
    ASSERT_TRUE(f.get("SAN")==49 || f.state().at("realityProtected").get<bool>());
    ASSERT_TRUE(f.run(".sc reality b").find("现实检定")!=std::string::npos);
    const auto before=f.data();
    ASSERT_TRUE(f.run(".sc reality x").find(".sc reality")!=std::string::npos);
    ASSERT_TRUE(f.data()==before);
}
TEST(Coc7r, RoundTableInitiativeNeedsNoProfile) {
    CocFixture f; f.setting("ruleSystem","coc7");
    for (int i=0;i<20;++i) {
        auto out=f.run(".c7r ri");
        ASSERT_TRUE(out.find("1D6=")!=std::string::npos);
        ASSERT_TRUE(out.find("向左")!=std::string::npos || out.find("向右")!=std::string::npos);
    }
}
TEST(Coc7r, MigrateFoldsSkillsOnlyOnRequest) {
    CocFixture f; f.stats();
    for (auto [k,v]:{std::pair{"取悦",40},{"话术",70},{"恐吓",20},{"说服",50},{"学识",30},{"生存(沙漠)",45},{"冲锋枪",35}}) f.set(k,v);
    ASSERT_EQ(f.data().at("话术").get<int>(),70);                         // switching never merges by itself
    auto out=f.run(".coc7r migrate");
    ASSERT_TRUE(out.find("说服 70")!=std::string::npos && out.find("冲锋枪")!=std::string::npos);
    ASSERT_EQ(f.get("说服"),70); ASSERT_EQ(f.get("神秘学"),30); ASSERT_EQ(f.get("生存"),45);
    for (const auto* old:{"取悦","话术","恐吓","学识","生存(沙漠)"}) ASSERT_FALSE(f.data().contains(old));
    ASSERT_EQ(f.data().at("冲锋枪").get<int>(),35);
    ASSERT_TRUE(f.run(".coc7r migrate").find("没有")!=std::string::npos);
    f.set("话术",10,"2001");
    f.msg.extra={{"role","member"}}; f.msg.atList={"2001"};
    ASSERT_EQ(f.run(".coc7r migrate"),f.i18n.tr(Locale::kZhHans,"gate.no_perm"));
    f.msg.extra={{"role","admin"}};
    f.run(".c7r migrate");
    ASSERT_EQ(f.cards.getAttr("2001","2000","说服").value_or(-1),10);
}
TEST(Coc7r, ShowAcceptsAnotherInvestigator) {
    CocFixture f; f.stats();
    for (auto [k,v]:{std::pair{"POW",50},{"INT",50},{"SAN",40}}) f.set(k,v,"2001");
    f.msg.atList={"2001"};
    ASSERT_TRUE(f.run(".coc7r show").find("2001")!=std::string::npos);
    f.msg.atList={};
    ASSERT_TRUE(f.run(".c7r show 2001").find("2001")!=std::string::npos);
    ASSERT_TRUE(f.run(".c7r show").find("2001")==std::string::npos);
}
TEST(Coc7r, SelfHelpSettlesExistingRollAndSpendsLuckAtomically) {
    CocFixture f; f.stats(); f.set("luck",10);
    f.run(".coc7r selfhelp INT 30 5");
    ASSERT_EQ(f.get("luck"),5); ASSERT_TRUE(f.get("SAN")>=51 && f.get("SAN")<=56);
    const int san=f.get("SAN");
    f.run(".coc7r selfhelp INT 26"); ASSERT_EQ(f.get("SAN"),san-1);
    const auto before=f.data(); f.run(".coc7r selfhelp INT 100 1"); ASSERT_TRUE(f.data()==before);
    f.run(".coc7r selfhelp INT 30 6"); ASSERT_TRUE(f.data()==before);
}
TEST(Coc7r, SkillSpecializationsAcceptParentheses) {
    CocFixture f; f.stats(); f.set("EDU",55);
    f.run(".st 宗教(道教)30");
    ASSERT_TRUE(f.run(".st show 宗教(道教)").find("30")!=std::string::npos);
    ASSERT_TRUE(f.run(".st show 母语(汉语)").find("55")!=std::string::npos);
    ASSERT_EQ(coc7r::canonical("Science(人类学)"),std::string("人类学"));
    ASSERT_EQ(coc7r::canonical("Fighting(Brawl)"),std::string("斗殴"));
}
TEST(Coc7r, ExplicitGrowthIsNotOverriddenByTakeFive) {
    const auto custom=legacy_args::growth("侦查0+3"); ASSERT_TRUE(custom.explicitGrowth);
    const auto standard=legacy_args::growth("侦查0"); ASSERT_FALSE(standard.explicitGrowth);
    CocFixture f; f.stats(); f.run(".coc7r options take5 on");
    f.run(".en 侦查0"); ASSERT_EQ(f.get("侦查"),5); // Every D100 exceeds skill 0.
    f.run(".en 侦查0+3"); ASSERT_EQ(f.get("侦查"),3);
    ASSERT_FALSE(coc7r::isSkill("力量")); ASSERT_TRUE(coc7r::isSkill("侦查"));
}
TEST(Coc7r, BotOffAndRollOffDoNotMutateCards) {
    CocFixture f; f.stats(); const auto before=f.data();
    f.setting("enabled","0"); ASSERT_TRUE(f.run(".coc7r loss 1").empty());
    ASSERT_TRUE(f.data()==before);
}


TEST(CheckArithmetic, ChecksAndAttributeEditsShareOneArithmeticModule) {
    CocFixture f;
    f.run(".set coc7");
    f.run(".st 力量60 敏捷50 侦查40 hp12");
    ASSERT_TRUE(f.run(".ra(10)力量+20-30").find("10/50") != std::string::npos);      // reported case
    ASSERT_TRUE(f.run(".ra(10)力量 +20 -30 攻击").find("10/50") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(10)力量 +20 -30 攻击").find("攻击") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(10)力量*2").find("10/120") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(10)(力量+敏捷)/2").find("10/55") != std::string::npos);
    // Without a fixed roll the leading parenthesis is arithmetic, not the "(N)" preview.
    ASSERT_TRUE(f.run(".ra (力量+敏捷)/2").find("/55") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(1d1)侦查").find("1/40") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(10)力量^0.5*10").find("10/77") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(10)力量70+10").find("10/80") != std::string::npos);      // inline value
    ASSERT_TRUE(f.run(".ra(10)60+10").find("10/70") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(1)力量-200").find("1/1") != std::string::npos);          // floor at 1
    ASSERT_TRUE(f.run(".ra(10)困难力量+20-30").find("10/25") != std::string::npos);  // difficulty after arithmetic
    ASSERT_TRUE(f.run(".ra(10)力量+克苏鲁").find("克苏鲁") != std::string::npos);    // missing attribute named
    ASSERT_TRUE(f.run(".ra(10)力量/0").find("力量/0") != std::string::npos);         // invalid expression explained
    ASSERT_TRUE(f.run(".ra(10)侦查").find("10/40") != std::string::npos);            // plain forms unchanged
    ASSERT_TRUE(f.run(".ra(10)侦查60").find("10/60") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(10)侦查 60 搜索").find("10/60") != std::string::npos);
    // 60-20+5; 50-1d1+2: left to right, as in the original Dice!.
    f.run(".st 力量-20+5");
    ASSERT_EQ(f.get("力量"), 45);
    f.run(".st 敏捷-1d1+2");
    ASSERT_EQ(f.get("敏捷"), 51);
    f.run(".st 敏捷-(1d1+1)");
    ASSERT_EQ(f.get("敏捷"), 49);
    f.run(".st 敏捷-5d1/2+2");
    ASSERT_EQ(f.get("敏捷"), 49);
    f.run(".st 敏捷+1d1*2");
    ASSERT_EQ(f.get("敏捷"), 51);
    f.run(".st 侦查20*2");
    ASSERT_EQ(f.get("侦查"), 40);
}

TEST(CheckArithmetic, DndChecksApplyTheWholeModifierChain) {
    CocFixture f;
    f.run(".setdnd on");
    f.run(".st 力量18");                                   // ability modifier +4
    ASSERT_TRUE(f.run(".rc 力量+2-1").find(" +5 = ") != std::string::npos);
    const auto spaced = f.run(".rc 力量 +2 -1 开门");
    ASSERT_TRUE(spaced.find(" +5 = ") != std::string::npos);
    ASSERT_TRUE(spaced.find("开门") != std::string::npos);
    ASSERT_TRUE(f.run(".rc 力量*2").find(" +8 = ") != std::string::npos);
    ASSERT_TRUE(f.run(".rc 力量+1d1").find(" +5 = ") != std::string::npos);
    ASSERT_TRUE(f.run(".rc 力量-5").find(" -1 = ") != std::string::npos);  // unchanged single modifier
    ASSERT_TRUE(f.run(".rc 力量+").find("力量+") != std::string::npos);     // explained, not guessed
}
