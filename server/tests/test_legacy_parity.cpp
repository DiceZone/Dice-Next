// 原版 Dice! 的指令逐项对照：同一条指令要做同一件事。
#include "test_framework.h"
#include "core/command_router.h"
#include "core/deck/card_deck.h"
#include "storage/group_account_settings.h"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>

using namespace dice;

namespace {

struct ParityDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("dicenext-legacy-parity-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ParityDir() { if (!std::filesystem::create_directory(path)) throw std::runtime_error("cannot create test directory"); }
    ~ParityDir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};

class ParityAdapter final : public IAdapter {
public:
    std::string role = "admin";
    std::set<std::string> admins;
    std::vector<std::string> actions;   // 发往平台的每个动作
    std::set<std::string> unknown;      // 还没有取得身份的成员
    bool knowsMemberRole(const std::string&, const std::string& user) const override { return !unknown.count(user); }
    std::string id() const override { return "parity"; }
    std::string name() const override { return id(); }
    std::string platform() const override { return "onebot_v11"; }
    std::string version() const override { return "test"; }
    bool configure(const json&) override { return true; }
    bool start() override { return true; }
    void stop() override {}
    bool isConnected() const override { return true; }
    std::string lastError() const override { return {}; }
    void sendMessage(const Message& m) override { actions.push_back((m.type == MessageType::kPrivate ? "qq " : "group ") + m.targetId + " " + m.content); }
    void sendReply(const Message&, const std::string&) override {}
    void onMessage(MessageCallback) override {}
    std::string getLoginId() const override { return "9005080"; }
    std::string getLoginName() const override { return "骰娘"; }
    std::string getGroupName(const std::string& group) const override { return "群" + group; }
    std::vector<std::string> getGroupMemberList(const std::string&) const override { return {}; }
    bool isGroupAdmin(const std::string&, const std::string& user) const override { return admins.count(user) != 0; }
    bool isGroupOwner(const std::string&, const std::string&) const override { return false; }
    std::string getSelfRole(const std::string& group) const override { return group == "20002" ? "member" : role; }
    bool supportsGroupLeave() const override { return true; }
    std::vector<std::pair<std::string, std::string>> getGroupList() const override { return {{"20001", "甲"}, {"20002", "乙"}, {"20003", "丙"}}; }
    int getGroupMemberCount(const std::string& group) const override { return group == "20002" ? 300 : 10; }
    json capabilities() const override { return {{"ban", true}, {"kick", true}}; }
    void setGroupKick(const std::string& g, const std::string& u) override { actions.push_back("kick " + g + " " + u); }
    void setGroupBan(const std::string& g, const std::string& u, int s) override { actions.push_back("ban " + g + " " + u + " " + std::to_string(s)); }
    void setGroupCard(const std::string& g, const std::string& u, const std::string& t) override { actions.push_back("card " + g + " " + u + " " + t); }
    void setGroupSpecialTitle(const std::string& g, const std::string& u, const std::string& t) override { actions.push_back("title " + g + " " + u + " " + t); }
    bool setGroupWholeBan(const std::string& g, bool on) override { actions.push_back("whole " + g + (on ? " on" : " off")); return true; }
};

struct ParityFixture {
    ParityDir dir;
    Database db;
    ConfigManager cfg{u8str(dir.path / "config")};
    DiceEngine engine{cfg};
    I18n i18n{u8str(std::filesystem::path(__FILE__).parent_path().parent_path() / "i18n")};
    LocaleResolver resolver{db, cfg};
    CharacterCardStore cards{db};
    CardDeck deck;
    AdapterManager adapters{db};
    CommandRouter router{db, cfg, engine, i18n, resolver, cards, deck, adapters};
    std::unique_ptr<ReplyManager> replies;
    std::shared_ptr<ParityAdapter> adapter = std::make_shared<ParityAdapter>();
    std::map<std::pair<std::string, std::string>, std::string> conf;
    Message msg;

    ParityFixture() {
        if (!db.open(u8str(dir.path / "test.db")) || !i18n.load()) throw std::runtime_error("cannot prepare the parity fixture");
        cfg.resetDefault();
        replies = std::make_unique<ReplyManager>(db, cfg);
        router.setReplyManager(replies.get());
        adapters.registerAdapter(adapter);
        router.setGameConf({
            [this](const auto& scope, const auto& key) { const auto it = conf.find({scope, key}); return it == conf.end() ? std::string() : it->second; },
            [this](const auto& scope, const auto& key, const auto& value) { if (value.empty()) conf.erase({scope, key}); else conf[{scope, key}] = value; },
            [this](const auto& scope) { std::vector<std::pair<std::string, std::string>> values;
                for (const auto& [address, value] : conf) if (address.first == scope) values.emplace_back(address.second, value); return values; },
            [this](const auto& scope, const auto& key, const auto& value) { conf[{scope, key}] = value; return true; },
        });
        msg.platform = "onebot_v11"; msg.adapterId = "parity"; msg.selfId = "9005080";
        msg.senderId = "10001"; msg.senderName = "希亚"; msg.targetId = "20001"; msg.type = MessageType::kGroup;
        msg.extra = {{"role", "admin"}};
        i18n.setOverride(Locale::kZhHans, "dice.roll.result", "{res}|");
        i18n.setOverride(Locale::kZhHans, "dice.roll.result_reason", "{res}|{reason}");
        i18n.setOverride(Locale::kZhHans, "deck.result", "{res}");
        presence("20001"); presence("20002"); presence("20003");
    }
    void presence(const std::string& group, const std::string& key = "__presence", const std::string& value = "1") {
        setAccountGroupSetting(*db.getStorage(), "parity", "onebot_v11", group, group, key, value);
    }
    std::string run(const std::string& content, std::vector<std::string> at = {}) {
        msg.content = content; msg.atList = std::move(at);
        adapter->actions.clear();
        return router.handleMessage(msg, Locale::kZhHans);
    }
    /// 当前窗口里设过的称呼；没有设过时是平台昵称。
    std::string nickname() {
        namespace orm = sqlite_orm;
        const auto rows = db.getStorage()->get_all<UserSettingRow>(orm::where(orm::c(&UserSettingRow::userId) == msg.senderId
            and orm::c(&UserSettingRow::groupId) == msg.targetId and orm::c(&UserSettingRow::key) == std::string("nick")));
        return rows.empty() ? msg.senderName : rows.front().value;
    }
    std::string last() const { return adapter->actions.empty() ? std::string() : adapter->actions.back(); }
    void master(bool on = true) {
        cfg.set<json>("dice/masters", on ? json::array({{{"platform", "onebot_v11"}, {"adapter_id", "parity"}, {"id", msg.senderId}}}) : json::array());
    }
    void trust(int level) {
        PlayerProfileRow row; row.platform = "onebot_v11"; row.userId = msg.senderId; row.trustLevel = level;
        db.getStorage()->remove_all<PlayerProfileRow>(); db.getStorage()->insert(row);
    }
    std::string text(const std::string& key, const I18n::Args& args = {}) { return i18n.tr(Locale::kZhHans, key, args); }
};

bool has(const std::string& text, const std::string& part) {
    const bool found = text.find(part) != std::string::npos;
    if (!found) std::cout << "  missing 「" << part << "」 in: " << text << std::endl;
    return found;
}

} // namespace

TEST(LegacyParity, NamedExpressionsRollTheirDice) {
    ParityFixture f;
    f.run(".st &剑击=1d8+1");
    for (const auto* mode : {"enhanced", "compatible", "original"}) {
        f.cfg.set<std::string>("dice/expression_mode", mode);
        ASSERT_TRUE(f.run(".r 剑击").starts_with("1D8+1=")); ASSERT_TRUE(f.run(".r 剑击").ends_with("|剑击"));
        ASSERT_TRUE(f.run(".r 沙漠之鹰").starts_with("1D10+1D6+3="));
        ASSERT_TRUE(f.run(".r .45左轮手枪").ends_with("|.45左轮手枪"));
        ASSERT_TRUE(f.run(".r 徒手").starts_with("1D3="));
        ASSERT_TRUE(f.run(".r 手枪").starts_with("D100="));   // 表里没有的名称仍是理由
        ASSERT_TRUE(has(f.run(".r 2#剑击"), "剑击"));
    }
    f.cfg.set<std::string>("dice/expression_mode", "enhanced");
    f.run(".st 力量80体型80");
    ASSERT_TRUE(has(f.run(".r 徒手"), "1D4"));             // 伤害加值
    f.run(".st &徒手=2");
    ASSERT_TRUE(has(f.run(".r 徒手"), "2"));               // 自己录入的优先
}

TEST(LegacyParity, RoundsMayBeRolled) {
    const auto parsed = roll_command::parse("1d3#d6 连击");
    ASSERT_EQ(parsed.expression, "1d3#d6"); ASSERT_EQ(parsed.reason, "连击");
    ParityFixture f;
    std::set<long long> rounds;
    for (int i = 0; i < 40; ++i) {
        const auto reply = f.run(".r1d3#d6");
        ASSERT_TRUE(reply.find("1d3#") == std::string::npos);
        rounds.insert(std::count(reply.begin(), reply.end(), '\n'));
    }
    ASSERT_TRUE(rounds.size() > 1);
}

TEST(LegacyParity, CheckDifficultiesAndHiddenSpelling) {
    ParityFixture f; f.run(".st 侦查50");
    ASSERT_TRUE(has(f.run(".ra 简单侦查"), "/100")); ASSERT_TRUE(has(f.run(".ra 困难侦查"), "/25"));
    ASSERT_TRUE(has(f.run(".ra 极难侦查"), "/10")); ASSERT_TRUE(has(f.run(".ra 极限侦查"), "/10"));
    std::string text = "自动成功困难侦查";
    const auto difficulty = legacy_args::takeDifficulty(text);
    ASSERT_TRUE(difficulty.automatic); ASSERT_EQ(difficulty.apply(50), 25); ASSERT_EQ(text, "侦查");
    f.run(".st 潜行1");
    for (int i = 0; i < 40; ++i) ASSERT_TRUE(f.run(".ra 自动成功潜行").find(f.text("dice.check.level.failure")) == std::string::npos);
    f.run(".ra_侦查");
    ASSERT_TRUE(f.last().starts_with("qq 10001 "));        // 结果只私聊给本人
}

TEST(LegacyParity, AnotherCardCanBeNamed) {
    ParityFixture f; f.run(".st 侦查50");
    f.run(".st 希亚::侦查77 &剑击=1d8+1");
    ASSERT_TRUE(f.cards.cardExists("10001", "希亚"));
    ASSERT_EQ(f.cards.getAttrByName("10001", "希亚", "侦查").value_or(0), 77);
    ASSERT_TRUE(has(f.run(".ra 侦查"), "/50"));            // 当前卡没有变
    ASSERT_TRUE(has(f.run(".ra 希亚:侦查"), "/77")); ASSERT_TRUE(has(f.run(".ra 希亚的侦查"), "/77"));
    ASSERT_TRUE(has(f.run(".st show 希亚:侦查"), "77"));
    ASSERT_TRUE(has(f.run(".ra 侦查"), "/50"));
}

TEST(LegacyParity, SkillAliases) {
    ParityFixture f;
    f.run(".st 步枪/霰弹枪60 luk55 机修33");
    for (const auto* name : {"步枪", "霰弹枪", "散弹枪", "步枪/霰弹枪"}) ASSERT_TRUE(has(f.run(std::string(".ra ") + name), "/60"));
    ASSERT_TRUE(has(f.run(".ra 幸运"), "/55")); ASSERT_TRUE(has(f.run(".ra 机械维修"), "/33"));
    ASSERT_EQ(CharacterCardStore::canonical("电脑使用"), CharacterCardStore::canonical("计算机使用"));
}

TEST(LegacyParity, SymptomsIgnoreTrailingText) {
    ParityFixture f;
    ASSERT_FALSE(f.run(".ti 3").empty()); ASSERT_FALSE(f.run(".li 9").empty()); ASSERT_EQ(f.run(".tiger"), "");
}

TEST(LegacyParity, PoolsReadTheCard) {
    ParityFixture f; f.run(".st 力量3 格斗2");
    ASSERT_TRUE(has(f.run(".ww 力量"), "3")); ASSERT_FALSE(f.run(".ww 力量+格斗a9").empty());
    ASSERT_EQ(f.run(".w侦探小说"), "");                     // 不是属性，不当成骰池
}

TEST(LegacyParity, NicknamesAreClearedNotRenamed) {
    ParityFixture f; f.run(".nn 甲"); f.run(".nn del");
    ASSERT_EQ(f.nickname(), "希亚");
    f.run(".nn 甲"); f.msg.targetId = "20002"; f.run(".nn 乙"); f.run(".nn clr");
    ASSERT_EQ(f.nickname(), "希亚");
    f.msg.targetId = "20001"; ASSERT_EQ(f.nickname(), "希亚");
}

TEST(LegacyParity, SendReachesTheNamedWindow) {
    ParityFixture f;
    f.cfg.set<json>("dice/masters", json::array({{{"platform", "onebot_v11"}, {"adapter_id", "parity"}, {"id", "77777"}}}));
    f.run(".send 55555 你好"); ASSERT_TRUE(has(f.last(), "qq 77777")); // 普通用户的话仍转交骰主
    f.master();
    f.run(".send 55555 你好"); ASSERT_EQ(f.last(), "qq 55555 你好");
    f.run(".send g 20002 你好"); ASSERT_EQ(f.last(), "group 20002 你好");
    f.run(".send u 55555 你好"); ASSERT_EQ(f.last(), "qq 55555 你好");
    f.run(".send me 你好"); ASSERT_EQ(f.last(), "qq 10001 你好");
    f.run(".send this 你好"); ASSERT_EQ(f.last(), "group 20001 你好");
}

TEST(LegacyParity, DismissIgnoresOtherBots) {
    ParityFixture f;
    ASSERT_EQ(f.run(".dismiss 1111"), ""); ASSERT_EQ(f.run(".dismiss 9001111"), "");
    ASSERT_EQ(f.router.groupSettingValue("onebot_v11", "20001", "leaving", "parity"), "");
    f.msg.type = MessageType::kPrivate; f.msg.targetId = "10001"; f.msg.extra = json::object();
    ASSERT_EQ(f.run(".dismiss"), f.text("dismiss.private"));
    ASSERT_EQ(f.run(".dismiss 20009"), f.text("group.not_found", {{"group", "20009"}}));
    ASSERT_EQ(f.run(".dismiss 20001"), f.text("gate.no_perm"));
    f.presence("20003", "left"); f.trust(3);
    ASSERT_TRUE(has(f.run(".dismiss 20003"), "20003"));
}

TEST(LegacyParity, DrawingSeveralCardsNeverRepeats) {
    ParityFixture f;
    std::filesystem::create_directory(f.dir.path / "decks");
    std::ofstream(f.dir.path / "decks" / "t.json", std::ios::binary) << R"({"测试牌堆":["甲","乙","丙"],"权重牌堆":["::[1d2+1]::红","蓝"]})";
    f.deck.setDiceEval([&](const std::string& text) -> long long { return f.engine.roll(text).modifiedTotal; });
    f.deck.loadDir(u8str(f.dir.path / "decks"));
    for (int i = 0; i < 20; ++i) {
        const auto cards = *f.deck.drawCards("测试牌堆", 3);
        ASSERT_EQ(std::set<std::string>(cards.begin(), cards.end()).size(), size_t(3));
        const auto weighted = *f.deck.drawCards("权重牌堆", 9);   // 红 2～3 张，蓝 1 张
        ASSERT_TRUE(weighted.size() == 3 || weighted.size() == 4);
        ASSERT_EQ(std::count(weighted.begin(), weighted.end(), "蓝"), 1);
        for (const auto& card : weighted) ASSERT_TRUE(card == "红" || card == "蓝");
    }
    const auto drawn = f.run(".draw 测试牌堆 5");
    for (const auto* card : {"甲", "乙", "丙"}) ASSERT_TRUE(has(drawn, card));
    ASSERT_TRUE(has(drawn, f.text("deck.all_drawn", {{"name", "测试牌堆"}, {"count", "3"}})));
}

TEST(LegacyParity, OriginalDeckSyntaxWithoutAGame) {
    ParityFixture f;
    f.run(".deck new 卡组=甲|::2::乙");
    ASSERT_TRUE(has(f.run(".deck show 卡组"), "甲 | 乙×2"));
    const auto all = f.run(".draw 卡组 3"); ASSERT_TRUE(has(all, "甲"));
    ASSERT_EQ(f.run(".draw 卡组"), f.text("deck.session_exhausted", {{"name", "卡组"}}));   // 抽空的提示不当成抽到的牌
    f.run(".deck reset 卡组"); ASSERT_TRUE(has(f.run(".deck show 卡组"), "3 / 3"));
    f.run(".deck set 数字=range 1 4"); ASSERT_TRUE(has(f.run(".deck show 数字"), "1 | 2 | 3 | 4"));
    f.run(".deck new 甲|乙"); ASSERT_TRUE(has(f.run(".deck show new"), "甲 | 乙"));
    f.run(".deck del 卡组"); ASSERT_FALSE(f.run(".draw 卡组").find("甲") != std::string::npos);
    ASSERT_TRUE(has(f.run(".deck new 临时 甲/乙"), "临时"));  // 原有的临时牌堆写法不变
}

TEST(LegacyParity, GamesTakeTheirRuleAndDecks) {
    struct Rules {
        Rules() { CommandRouter::reloadRulePacks({u8str(std::filesystem::path(__FILE__).parent_path().parent_path() / "resources/default-data/rules")}); }
        ~Rules() { CommandRouter::reloadRulePacks({}); }
    } rules;
    ParityFixture f;
    f.run(".deck new 卡组=甲|乙");
    f.run(".setdnd on"); ASSERT_EQ(f.router.groupSettingValue("onebot_v11", "20001", "dndMode", "parity"), "1");
    f.run(".game new COC7-黑水镇");
    ASSERT_EQ(f.router.groupSettingValue("onebot_v11", "20001", "dndMode", "parity"), "0");
    ASSERT_TRUE(has(f.run(".deck show 卡组"), "甲 | 乙"));
    f.msg.senderId = "10002"; f.msg.extra = {{"role", "member"}};
    ASSERT_FALSE(f.run(".deck del 卡组").empty());          // 开团后由 GM 管理
    ASSERT_TRUE(has(f.run(".deck show 卡组"), "甲 | 乙"));
}

TEST(LegacyParity, CardsFromTemplates) {
    ParityFixture f;
    ASSERT_TRUE(has(f.run(".pc new COC7:pc:希亚"), "希亚"));
    ASSERT_TRUE(f.cards.getAttrByName("10001", "希亚", "力量").has_value());
    ASSERT_TRUE(has(f.run(".pc temp pc"), "3d6*5"));
    f.run(".pc tag"); ASSERT_EQ(f.cards.boundCard("10001", "20001"), "");
    ASSERT_TRUE(has(f.run(".pc clr"), ".pc clr all")); ASSERT_TRUE(f.cards.cardExists("10001", "希亚"));
    f.run(".pc clr all"); ASSERT_FALSE(f.cards.cardExists("10001", "希亚"));
}

TEST(LegacyParity, GroupModeration) {
    ParityFixture f; f.adapter->admins = {"10009"};
    ASSERT_TRUE(has(f.run(".group ban 1", {"10002"}), "1 分钟")); ASSERT_EQ(f.last(), "ban 20001 10002 60");
    ASSERT_FALSE(f.run(".group ban 10002 1d1+1").empty()); ASSERT_EQ(f.last(), "ban 20001 10002 120");
    f.run(".group ban 10002 0"); ASSERT_EQ(f.last(), "ban 20001 10002 0");
    for (const auto* bad : {".group ban 10002", ".group ban 10002 99999", ".group ban 10009 5", ".group kick", ".group ban 5"}) {
        f.run(bad); ASSERT_TRUE(f.adapter->actions.empty());
    }
    for (const auto* text : {".group survey", ".group diver"}) { f.run(text); ASSERT_TRUE(f.adapter->actions.empty()); }
    f.adapter->unknown = {"10009"};                         // 不知道身份时不能当成普通成员
    ASSERT_EQ(f.run(".group kick 10002 10009"), f.text("group.members_loading")); ASSERT_TRUE(f.adapter->actions.empty());
    ASSERT_EQ(f.run(".group ban 10009 5"), f.text("group.members_loading")); ASSERT_TRUE(f.adapter->actions.empty());
    f.msg.content = ".group ban 5"; f.msg.atList = {"10009"}; ASSERT_EQ(f.router.unresolvedMentionTarget(f.msg), "10009");
    f.adapter->unknown.clear();
    ASSERT_TRUE(has(f.run(".group kick 10002 10009 10003"), "10009"));
    ASSERT_EQ(f.adapter->actions.size(), size_t(2)); ASSERT_EQ(f.last(), "kick 20001 10003");
    f.run(".group card 10002 调查员 甲"); ASSERT_EQ(f.last(), "card 20001 10002 调查员 甲");
    f.run(".group title 10002 名侦探"); ASSERT_TRUE(f.adapter->actions.empty());   // 骰娘不是群主
    f.adapter->role = "owner"; f.run(".group title 10002 名侦探"); ASSERT_EQ(f.last(), "title 20001 10002 名侦探");
    f.run(".group pause"); ASSERT_EQ(f.last(), "whole 20001 on");
    f.run(".group restart"); ASSERT_EQ(f.last(), "whole 20001 off");
    // @ 的是被处置的成员，不是在叫别的骰娘。
    for (const auto* text : {".group ban", ".group kick", ".group card 甲", ".user state", ".user diss"}) {
        f.msg.content = text; f.msg.atList = {"10002"};
        ASSERT_FALSE(f.router.isForAnotherBot(f.msg));
    }
    f.msg.content = ".group"; ASSERT_TRUE(f.router.isForAnotherBot(f.msg)); f.msg.atList.clear();
    // 普通成员只能改自己的名片。
    f.msg.extra = {{"role", "member"}};
    ASSERT_EQ(f.run(".group kick 10002"), f.text("gate.no_perm")); ASSERT_TRUE(f.adapter->actions.empty());
    f.run(".group card 10001 自己"); ASSERT_EQ(f.last(), "card 20001 10001 自己");
    f.run(".group card 10002 别人"); ASSERT_TRUE(f.adapter->actions.empty());
    // 群内身份不能带到别的群。
    f.msg.extra = {{"role", "admin"}};
    f.run(".group 20003 kick 10002"); ASSERT_TRUE(f.adapter->actions.empty());
    f.trust(4); f.run(".group 20003 kick 10002"); ASSERT_EQ(f.last(), "kick 20003 10002");
    f.run(".group 20002 kick 10002"); ASSERT_TRUE(f.adapter->actions.empty());       // 骰娘在那里只是成员
}

TEST(LegacyParity, GroupTerms) {
    ParityFixture f;
    ASSERT_EQ(f.run(".group +免清"), f.text("group.term_denied", {{"term", "免清"}}));
    f.trust(4);
    f.run(".group +免清"); ASSERT_TRUE(f.router.groupCleanupProtected("onebot_v11", "20001", "parity"));
    f.run(".group 20002 +忽略"); ASSERT_EQ(f.router.groupSettingValue("onebot_v11", "20002", "locked", "parity"), "1");
    ASSERT_TRUE(has(f.run(".group 20002 clr"), f.text("gate.no_perm")));             // 只接受解除忽略
    f.run(".group 20002 -忽略"); ASSERT_EQ(f.router.groupSettingValue("onebot_v11", "20002", "locked", "parity"), "0");
}

TEST(LegacyParity, AdministratorOptions) {
    ParityFixture f;
    ASSERT_EQ(f.run(".admin DisabledJrrp 1"), f.text("gate.not_master"));
    f.trust(4);
    f.run(".admin DisabledJrrp 1"); ASSERT_TRUE(f.cfg.get<bool>("dice/disabled_jrrp", false));
    ASSERT_TRUE(has(f.run(".admin disabledjrrp"), "= 1"));
    f.run(".admin DisabledListenAt 1"); ASSERT_FALSE(f.cfg.get<bool>("dice/listen_at_when_off", true));
    f.run(".admin GroupClearLimit 7"); ASSERT_EQ(f.cfg.get<int>("dice/group_clear_limit", 0), 7);
    ASSERT_TRUE(has(f.run(".admin DefaultCOCRoomRule 9"), "0～7"));
    f.run(".admin DefaultCOCRoomRule 3"); ASSERT_TRUE(has(f.run(".setcoc show"), "3"));
    f.run(".admin off"); ASSERT_TRUE(f.cfg.get<bool>("dice/silent_global", false));
    f.run(".admin on"); ASSERT_FALSE(f.cfg.get<bool>("dice/silent_global", true));
    ASSERT_TRUE(has(f.run(".admin state"), "所在群：3"));
    f.run(".admin blackqq 55555"); ASSERT_TRUE(has(f.run(".admin isban 55555"), "55555 在黑名单中"));
    ASSERT_EQ(f.run(".admin add 55555"), f.text("gate.not_master"));                 // 授权仍只归骰主
    f.run(".admin notice me 6"); ASSERT_TRUE(has(f.run(".admin notice"), "qq 10001"));
    f.run(".admin notice -me"); ASSERT_EQ(f.run(".admin notice"), f.text("admin.notice_none"));
    f.run(".admin delete"); ASSERT_EQ(f.run(".admin state"), f.text("gate.not_master"));
}

TEST(LegacyParity, CustomRepliesByChat) {
    ParityFixture f;
    ASSERT_EQ(f.run(".reply 早安 早|早上好"), f.text("gate.not_admin"));
    f.trust(4);
    f.run(".reply 早安 早|早上好");
    auto rules = f.replies->listRules(); ASSERT_EQ(rules->size(), size_t(1)); ASSERT_EQ(rules->front().results.size(), size_t(2));
    f.run(".reply 早安=午安"); rules = f.replies->listRules();                        // 相同触发词覆盖
    ASSERT_EQ(rules->size(), size_t(1)); ASSERT_EQ(rules->front().results.front(), "午安");
    f.run(".replyre ^晚.*$ 晚安"); ASSERT_EQ(f.replies->matchMessage("晚上好").size(), size_t(1));
    ASSERT_TRUE(has(f.run(".replyre ^晚( 晚安"), f.text("reply.invalid", {{"reason", ""}}).substr(0, 9)));
    f.run(".reply set Prefix=查询 Limit=cd:30 Text=请稍候 {nick}");
    const auto rule = f.replies->matchMessage("查询天气"); ASSERT_EQ(rule.size(), size_t(1));
    ASSERT_EQ(rule.front().cooldownSec, 30); ASSERT_EQ(rule.front().results.front(), "请稍候 {nick}");
    ASSERT_TRUE(has(f.run(".reply list"), "查询")); ASSERT_TRUE(has(f.run(".reply show 查询"), "前缀匹配"));
    f.run(".reply del 查询"); ASSERT_TRUE(f.replies->matchMessage("查询天气").empty());
    ASSERT_EQ(f.run(".reply off"), f.text("reply.off"));
}

TEST(LegacyParity, HelpEntriesAndNames) {
    ParityFixture f;
    f.run(".helpdoc 团规 不许迟到"); ASSERT_TRUE(f.run(".help 团规").find("不许迟到") == std::string::npos);
    f.trust(4); f.run(".helpdoc 团规 不许迟到"); ASSERT_TRUE(has(f.run(".help 团规"), "不许迟到"));
    ASSERT_TRUE(has(f.run(".rule 团规"), "不许迟到"));                               // 没有规则书时查帮助
    f.run(".helpdoc 团规 reset"); ASSERT_TRUE(f.run(".help 团规").find("不许迟到") == std::string::npos);
    ASSERT_EQ(f.run(".help 奖惩骰"), f.run(".help rb")); ASSERT_EQ(f.run(".help 角色卡"), f.run(".help pc"));
    ASSERT_TRUE(has(f.run(".help admin"), ".admin add")); ASSERT_TRUE(has(f.run(".help 自定义回复"), ".reply"));
    f.master(); f.run(".str SelfName 小骰"); ASSERT_EQ(f.cfg.get<std::string>("dice/self_name", ""), "小骰");
    f.run(".str fun.nn.too_long 太长"); ASSERT_EQ(f.text("fun.nn.too_long"), "太长");
    f.run(".str fun.nn.too_long reset"); ASSERT_TRUE(f.text("fun.nn.too_long") != "太长");
}

TEST(LegacyParity, PluginsMayTakeOverEvents) {
    ParityFixture f;
    f.cfg.set<json>("dice/censor", {{"enabled", true}, {"words", {{"违禁", "Danger"}}}});
    f.router.reloadSensitiveWordRules();
    ASSERT_TRUE(f.run(".r 违禁").find("|违禁") == std::string::npos);
    std::string seen; bool stop = true;
    f.router.setLegacyEventHook([&](const std::string& hook, const Message&, json& event) {
        seen = hook + ":" + std::to_string(event.value("danger", 0));
        event["break"] = stop; event["msg_reply"] = "插件处理";
        return true;
    });
    ASSERT_EQ(f.run(".r 违禁"), "插件处理"); ASSERT_EQ(seen, "WordCensored:4");
    stop = false; ASSERT_TRUE(f.run(".r 违禁").ends_with("|违禁"));                   // 插件放行
    f.msg.content = ".authorize 申请开团";
    ASSERT_EQ(f.router.handleGroupAuthorization(f.msg, Locale::kZhHans).value_or(""), "插件处理"); ASSERT_TRUE(seen.starts_with("GroupAuthorize"));
}
