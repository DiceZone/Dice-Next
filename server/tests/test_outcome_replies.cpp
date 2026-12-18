#include "test_framework.h"
#include "adapter/onebot_member_snapshot.h"
#include "common/check_reply.h"
#include "common/weighted_templates.h"
#include "common/template_preview.h"
#include "core/command_router.h"
#include "storage/group_account_settings.h"

#include <chrono>
#include <filesystem>

using namespace dice;

namespace {
struct OutcomeTempDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("dicenext-outcome-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    OutcomeTempDir() { std::filesystem::create_directory(path); }
    ~OutcomeTempDir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};
struct OutcomeFixture {
    OutcomeTempDir dir;
    Database db;
    ConfigManager cfg{u8str(dir.path / "config")};
    DiceEngine engine{cfg};
    I18n i18n{u8str(std::filesystem::path(__FILE__).parent_path().parent_path() / "i18n")};
    LocaleResolver resolver{db, cfg};
    CharacterCardStore cards{db};
    CardDeck deck;
    AdapterManager adapters{db};
    CommandRouter router{db, cfg, engine, i18n, resolver, cards, deck, adapters};
    Message msg;
    OutcomeFixture() {
        if (!db.open(u8str(dir.path / "test.db"))) throw std::runtime_error("cannot open test database");
        cfg.resetDefault();
        msg.platform = "onebot_v11"; msg.adapterId = "outcome-test"; msg.selfId = "9000";
        msg.senderId = "1000"; msg.senderName = "玩家"; msg.targetId = "2000";
        msg.type = MessageType::kGroup; msg.extra = {{"role", "admin"}};
    }
    std::string run(const std::string& command) {
        msg.content = command;
        return router.handleMessage(msg, Locale::kZhHans);
    }
    std::string render(const std::string& command) {
        msg.content = command;
        CommandRouter::ReplyContext context{msg};
        I18n::beginOutboundCapture(ContentFormat::kPlainText);
        auto result = router.handleMessage(context, Locale::kZhHans);
        const auto format = I18n::endOutboundCapture();
        return router.finalizeReply(msg, context.subject(), std::move(result), format);
    }
    void set(const std::string& key, const std::string& value) { i18n.setOverride(Locale::kZhHans, key, value); }
    void family(const std::string& name, const std::string& suffix = "") {
        for (const auto& f : check_reply::families()) if (f.name == name)
            for (const auto& grade : f.grades) set(check_reply::key(name, grade), name + ":" + grade + suffix);
    }
    void setting(const std::string& key, const std::string& value) {
        setAccountGroupSetting(*db.getStorage(), msg.adapterId, msg.platform, msg.targetId, msg.targetId, key, value);
    }
};

class OutcomePrivateAdapter final : public IAdapter {
public:
    std::vector<Message> sent;
    json members = json::array();
    std::string getUserName(const std::string& uid, const std::string& group) const override {
        return group == "2000" ? onebot_members::name(members, uid) : std::string();
    }
    std::string id() const override { return "outcome-test"; }
    std::string name() const override { return id(); }
    std::string platform() const override { return "onebot_v11"; }
    std::string version() const override { return "test"; }
    bool configure(const json&) override { return true; }
    bool start() override { return true; }
    void stop() override {}
    bool isConnected() const override { return true; }
    std::string lastError() const override { return {}; }
    void sendMessage(const Message& m) override { sent.push_back(m); }
    void sendReply(const Message&, const std::string&) override {}
    void onMessage(MessageCallback) override {}
    std::string getLoginId() const override { return "9000"; }
    std::string getLoginName() const override { return "test"; }
    std::string getGroupName(const std::string&) const override { return {}; }
    std::vector<std::string> getGroupMemberList(const std::string&) const override { return {}; }
    bool isGroupAdmin(const std::string&, const std::string&) const override { return false; }
    bool isGroupOwner(const std::string&, const std::string&) const override { return false; }
    void setGroupKick(const std::string&, const std::string&) override {}
    void setGroupBan(const std::string&, const std::string&, int) override {}
};

std::vector<std::string> split(const std::string& text, char delim = '|') {
    std::vector<std::string> out;
    std::istringstream stream(text); std::string part;
    while (std::getline(stream, part, delim)) out.push_back(part);
    return out;
}
}

TEST(OutcomeReplies, RegistryMatchesAllLocalesAndOptionalSlotsStartEmpty) {
    OutcomeFixture f;
    ASSERT_TRUE(f.i18n.load());
    size_t count = 0;
    for (const auto& family : check_reply::families()) for (const auto& grade : family.grades) {
        const auto key = check_reply::key(family.name, grade);
        ASSERT_TRUE(check_reply::familyForKey(key) != nullptr);
        ASSERT_TRUE(check_reply::variables(key).size() >= 9);
        for (const auto loc : {Locale::kZhHans, Locale::kZhHant, Locale::kEn, Locale::kJa}) {
            const auto defaults = f.i18n.flatten(loc);
            ASSERT_TRUE(defaults.count(key) != 0);
            ASSERT_EQ(defaults.at(key), "");
            for (const auto& fallback : check_reply::fallbackKeys(key)) ASSERT_TRUE(defaults.count(fallback) != 0);
        }
        ++count;
    }
    ASSERT_EQ(count, size_t(50));
    ASSERT_TRUE(check_reply::familyForKey("dice.outcome.invalid.regular") == nullptr);
}

TEST(OutcomeReplies, EmptyInheritanceLocalePersonaAndLiteralEmptyCandidates) {
    OutcomeFixture f;
    ASSERT_TRUE(f.i18n.load());
    const auto keys = check_reply::candidates("bonus", "regular");
    ASSERT_FALSE(f.i18n.trCandidates(Locale::kZhHans, keys).has_value());
    f.set(keys[1], "standard");
    f.set(keys[0], "");
    ASSERT_EQ(*f.i18n.trCandidates(Locale::kZhHans, keys), "standard");
    // Empty slots in another language do not unexpectedly borrow Chinese overrides.
    ASSERT_FALSE(f.i18n.trCandidates(Locale::kEn, keys).has_value());
    f.set(keys[0], "global bonus");
    f.i18n.setPersonaBundles(42, Locale::kZhHans, {{keys[0], ""}, {keys[1], "persona standard"}});
    {
        auto scope = f.i18n.scopedPersona(42);
        ASSERT_EQ(*f.i18n.trCandidates(Locale::kZhHans, keys), "global bonus");
        f.i18n.clearOverride(Locale::kZhHans, keys[0]);
        ASSERT_EQ(*f.i18n.trCandidates(Locale::kZhHans, keys), "persona standard");
    }
    const auto weightedEmpty = weighted_templates::encode(json::array({{{"text", ""}, {"weight", 1}}, {{"text", "disabled"}, {"weight", 0}}}));
    f.set(keys[0], weightedEmpty);
    const auto muted = f.i18n.trCandidates(Locale::kZhHans, keys);
    ASSERT_TRUE(muted.has_value()); ASSERT_EQ(*muted, "");
    f.set("dice.check.result", "");
    ASSERT_EQ(f.i18n.tr(Locale::kZhHans, "dice.check.result"), "");
}

TEST(OutcomeReplies, WeightedNestedSampleAndPreRenderedPlainRemainIntact) {
    OutcomeFixture f;
    const auto key = check_reply::key("standard", "critical");
    f.i18n.setOverride(Locale::kZhHans, key, weighted_templates::encode(json::array({
        {{"text", "never"}, {"weight", 0}},
        {{"text", "**{nick}** {sample:{sample:good|good}|good}: `{result}`"}, {"weight", 3}}
    })), ContentFormat::kMarkdown);
    I18n::beginOutboundCapture(ContentFormat::kPlainText);
    const auto plain = f.i18n.trCandidates(Locale::kZhHans, {key}, {{"nick", "A*B"}, {"result", "1"}});
    const auto format = I18n::endOutboundCapture();
    ASSERT_TRUE(plain.has_value()); ASSERT_EQ(*plain, "A*B good: 1");
    ASSERT_TRUE(format == ContentFormat::kPlainText);
    I18n::beginOutboundCapture(ContentFormat::kMarkdown);
    const auto rich = f.i18n.trCandidates(Locale::kZhHans, {key}, {{"nick", "A*B"}, {"result", "1"}});
    const auto richFormat = I18n::endOutboundCapture();
    ASSERT_EQ(*rich, "**A\\*B** good: `1`");
    ASSERT_TRUE(richFormat == ContentFormat::kMarkdown);
}

TEST(OutcomeReplies, CocAllGradesMultiHouseRulesAndLegacyFallback) {
    OutcomeFixture f;
    f.set("dice.check.result", "old:{roll}/{rate}|{level}");
    f.set("dice.check.result_reason", "reason:{reason}|{level}");
    // Imported legacy labels still affect original templates when new slots are unset.
    f.set(legacyv2::msgKeyMap().at("strSuccess"), "old success");
    ASSERT_EQ(f.run(".ra(50)60"), "old:50/60|old success");
    ASSERT_EQ(f.run(".ra(50)60 测试"), "reason:测试|old success");
    f.family("standard");
    for (const auto& [number, grade] : std::vector<std::pair<int, std::string>>{
        {1, "critical"}, {10, "extreme"}, {25, "hard"}, {50, "regular"}, {80, "failure"}, {100, "fumble"}})
        ASSERT_EQ(f.run(".ra(" + std::to_string(number) + ")60"), "standard:" + grade);
    ASSERT_EQ(f.run(".ra 3#(50)60"), "standard:regular\nstandard:regular\nstandard:regular");
    f.setting("cocRule", "7");
    ASSERT_EQ(f.run(".ra(1)60"), "standard:extreme");
    f.i18n.clearOverride(Locale::kZhHans, check_reply::key("standard", "regular"));
    ASSERT_EQ(f.run(".ra(50)60"), "old:50/60|old success");
}

TEST(OutcomeReplies, MarkdownGradeLabelsKeepTheirStyleInCheckResults) {
    OutcomeFixture f;
    f.i18n.setOverride(Locale::kZhHans, "dice.check.result", "{roll}/{rate} {level}", ContentFormat::kMarkdown);
    f.i18n.setOverride(Locale::kZhHans, "dice.level.failure", "**失败**", ContentFormat::kMarkdown);
    // Sent as "80/60 \*\*失败\*\*" (literal stars) before grade labels became fragments.
    I18n::beginOutboundCapture(ContentFormat::kMarkdown);
    ASSERT_EQ(f.run(".ra(80)60"), "80/60 **失败**");
    I18n::endOutboundCapture();
    I18n::beginOutboundCapture(ContentFormat::kPlainText);
    ASSERT_EQ(f.run(".ra(80)60"), "80/60 失败");
    I18n::endOutboundCapture();
    // A label saved as plain text keeps its stars as literal characters.
    f.i18n.setOverride(Locale::kZhHans, "dice.level.failure", "**失败**", ContentFormat::kPlainText);
    I18n::beginOutboundCapture(ContentFormat::kMarkdown);
    ASSERT_EQ(f.run(".ra(80)60"), "80/60 \\*\\*失败\\*\\*");
    I18n::endOutboundCapture();
}

TEST(OutcomeReplies, BonusPenaltyAttachedSyntaxAndUnjudgedRolls) {
    OutcomeFixture f;
    f.family("standard"); f.family("bonus"); f.family("penalty");
    for (const auto& cmd : {".rb 60", ".rab侦查60", ".ra b 60", ".rc b 60"})
        ASSERT_TRUE(f.run(cmd).starts_with("bonus:"));
    for (const auto& cmd : {".rp 60", ".rap侦查60", ".ra p 60", ".rc p 60"})
        ASSERT_TRUE(f.run(cmd).starts_with("penalty:"));
    for (const auto& family : {"bonus", "penalty"})
        for (const auto& grade : check_reply::families()[1].grades) f.set(check_reply::key(family, grade), "");
    ASSERT_TRUE(f.run(".rb 60").starts_with("standard:"));
    ASSERT_TRUE(f.run(".rp 60").starts_with("standard:"));
    f.set("dice.roll.result", "plain:{res}");
    f.set("dice.roll.result_reason", "plain:{res}");
    ASSERT_TRUE(f.run(".r d1").starts_with("plain:"));
    ASSERT_TRUE(f.run(".rb").starts_with("plain:"));
    ASSERT_TRUE(f.run(".rp").starts_with("plain:"));
}

TEST(OutcomeReplies, BrpSpecialIsNotCocExtremeAndResistanceUsesActualWinner) {
    OutcomeFixture f;
    f.family("brp", "|{result}"); f.family("resist");
    for (int i = 0; i < 40; ++i) {
        const auto parts = split(f.run(".ba 60"));
        ASSERT_EQ(parts.size(), size_t(2));
        const int result = std::stoi(parts[1]);
        const auto grade = result >= 99 ? "fumble" : result > 60 ? "failure" : result <= 3 ? "critical" : result <= 12 ? "special" : "regular";
        ASSERT_EQ(parts[0], std::string("brp:") + grade);
    }
    ASSERT_EQ(f.run(".bav 10000 1"), "resist:regular");
    ASSERT_EQ(f.run(".bav 1 10000"), "resist:failure");
}

TEST(OutcomeReplies, OpposedOutcomeIsRelativeToFirstSideNotItsSuccessLevel) {
    OutcomeFixture f;
    f.family("opposed", "|{ra}|{rb}");
    auto rank = [](int roll) { return roll == 100 ? 0 : roll == 1 ? 5 : roll <= 12 ? 4 : roll <= 30 ? 3 : roll <= 60 ? 2 : 1; };
    for (int i = 0; i < 40; ++i) {
        const auto parts = split(f.run(".rav 60 60")); ASSERT_EQ(parts.size(), size_t(3));
        const int a = std::stoi(parts[1]), b = std::stoi(parts[2]);
        const int ar = rank(a), br = rank(b);
        const auto grade = ar > br ? "regular" : ar < br ? "failure" : ar >= 2 && a != b ? (a < b ? "regular" : "failure") : "tie";
        ASSERT_EQ(parts[0], std::string("opposed:") + grade);
    }
}

TEST(OutcomeReplies, SanAndGrowthBranchesDoNotAlterCardMutations) {
    OutcomeFixture f;
    f.family("sanity", "|{result}|{loss}|{final}");
    f.family("growth", "|{result}|{final}");
    for (int i = 0; i < 12; ++i) {
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "理智", 60);
        const auto parts = split(f.run(".sc 0/1"));
        ASSERT_EQ(parts.size(), size_t(4));
        const int result = std::stoi(parts[1]);
        const int loss = result > 60 ? 1 : 0;
        ASSERT_EQ(std::stoi(parts[2]), loss);
        ASSERT_EQ(std::stoi(parts[3]), 60 - loss);
        ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "理智").value_or(-1), 60 - loss);
        const auto growth = split(f.run(".en 侦查 60 -1/+2"));
        ASSERT_EQ(growth.size(), size_t(3));
        const bool passed = std::stoi(growth[1]) > 60;
        ASSERT_EQ(growth[0], passed ? "growth:regular" : "growth:failure");
        ASSERT_EQ(std::stoi(growth[2]), passed ? 62 : 59);
        ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "侦查").value_or(-1), passed ? 62 : 59);
    }
}

TEST(OutcomeReplies, DndRequiresThresholdAndUsesPerRoundOutcomeWithoutRerolling) {
    OutcomeFixture f; f.setting("dndMode", "1");
    f.set("dnd.rdc.result", "legacy:{detail}"); f.set("dnd.rc.result", "unjudged");
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "力量", 16);
    f.family("standard"); f.family("dnd_check", "|{turn}|{result}");
    ASSERT_EQ(f.run(".rc 力量"), "unjudged");
    ASSERT_TRUE(f.run(".rdc 力量").starts_with("legacy:"));
    ASSERT_TRUE(f.run(".rdc 力量 +100 15").starts_with("dnd_check:regular|1|"));
    ASSERT_TRUE(f.run(".rdc 力量 -100 15").starts_with("dnd_check:failure|1|"));
    const auto rounds = split(f.run(".rdc 9# 力量 13"), '\n');
    ASSERT_EQ(rounds.size(), size_t(9));
    for (size_t i = 0; i < rounds.size(); ++i) {
        const auto parts = split(rounds[i]); ASSERT_EQ(parts.size(), size_t(3));
        ASSERT_EQ(std::stoi(parts[1]), static_cast<int>(i + 1));
        ASSERT_EQ(parts[0], std::stoi(parts[2]) >= 13 ? "dnd_check:regular" : "dnd_check:failure");
    }
    for (const auto& grade : {"regular", "failure"}) {
        f.i18n.clearOverride(Locale::kZhHans, check_reply::key("dnd_check", grade));
        f.i18n.clearOverride(Locale::kZhHans, check_reply::key("standard", grade));
    }
    const auto legacy = f.run(".rdc 2# 力量 13");
    ASSERT_TRUE(legacy.starts_with("legacy:"));
    ASSERT_EQ(legacy.find("legacy:"), legacy.rfind("legacy:"));
}

TEST(OutcomeReplies, DeathSaveUsesNaturalDieAndPreservesTerminalStatus) {
    OutcomeFixture f;
    f.family("death_save", "|{roll}");
    f.set("dnd.ds.dead", "DEAD"); f.set("dnd.ds.stabilized", "STABLE");
    for (int i = 0; i < 30; ++i) {
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "hp", 0);
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "dssuccess", 2);
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "dsfail", 2);
        const auto out = f.run(".ds +100");
        const auto lines = split(out, '\n'); const auto parts = split(lines[0]);
        ASSERT_EQ(parts.size(), size_t(2));
        const int roll = std::stoi(parts[1]);
        ASSERT_EQ(parts[0], roll == 20 ? "death_save:critical" : roll == 1 ? "death_save:fumble" : "death_save:regular");
        if (roll == 20) ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "hp").value_or(-1), 1);
        else ASSERT_TRUE(out.ends_with(roll == 1 ? "\nDEAD" : "\nSTABLE"));
    }
}

TEST(OutcomeReplies, PsychologyNamesTheMentionedInvestigatorInBothReplies) {
    OutcomeFixture f;
    auto adapter = std::make_shared<OutcomePrivateAdapter>(); f.adapters.registerAdapter(adapter);
    f.msg.senderName = "幸久";
    f.msg.extra["card"] = "守秘人的名片";
    f.msg.atList = {"all", "3000"};
    adapter->members = json::array({
        {{"user_id", "1000"}, {"card", "守秘人的名片"}},
        {{"user_id", 3000}, {"card", "阿澈"}, {"nickname", "平台昵称"}}
    });
    f.set("dice.rx.receipt", "{nick} 为「{target}」进行了一次心理学暗骰。");
    f.set("dice.rx.private", "{target}|{rate}");
    f.cards.setAttr("3000", f.msg.targetId, "心理学", 47);
    ASSERT_EQ(f.run(".rx"), "幸久 为「阿澈」进行了一次心理学暗骰。");
    ASSERT_EQ(adapter->sent.size(), size_t(1));
    ASSERT_TRUE(adapter->sent.front().type == MessageType::kPrivate);
    ASSERT_EQ(adapter->sent.front().targetId, "1000");
    ASSERT_EQ(adapter->sent.front().content, "阿澈|47");

    adapter->members[1]["user_id"] = "3000";
    adapter->members[1]["card"] = "";
    f.set("dice.rx.receipt", "{target}");
    ASSERT_EQ(f.run(".rx 60"), "平台昵称");
    ASSERT_EQ(adapter->sent.back().content, "平台昵称|60");
    adapter->members[1]["card"] = "[CQ:at,qq=all]{roll}";
    ASSERT_EQ(f.run(".rx"), "［CQ:at,qq=all]{roll}");
    f.msg.targetId = "2001";
    ASSERT_EQ(f.run(".rx"), "3000");
}

TEST(OutcomeReplies, PsychologyUsesTheTargetsNamesWithoutLoadingTheMemberList) {
    OutcomeFixture f;
    auto adapter = std::make_shared<OutcomePrivateAdapter>(); f.adapters.registerAdapter(adapter);
    f.set("dice.rx.receipt", "{target}");
    f.msg.extra["card"] = "守秘人";
    f.msg.atList = {"3000"};
    Message player = f.msg;
    player.senderId = "3000"; player.senderName = "曾经发言的调查员";
    f.router.recordPlayerActivity(player, false);
    ASSERT_EQ(f.run(".rx"), "曾经发言的调查员");
    f.msg.extra["atNames"] = {{"1000", "守秘人"}, {"3000", "@雾岛"}};
    ASSERT_EQ(f.run(".rx"), "雾岛");
    f.msg.extra["atNames"]["3000"] = "@3000";
    ASSERT_EQ(f.run(".rx"), "曾经发言的调查员");
    f.msg.extra["atNames"]["3000"] = "雾岛";
    player.atList.clear(); player.content = ".nn 南风";
    f.router.handleMessage(player, Locale::kZhHans);
    ASSERT_EQ(f.run(".rx"), "南风");
}

TEST(OutcomeReplies, PsychologyFollowsTheMentionedPlayersCurrentCard) {
    OutcomeFixture f;
    auto adapter = std::make_shared<OutcomePrivateAdapter>();
    f.adapters.registerAdapter(adapter);
    f.set("dice.rx.receipt", "{nick} 为「{target}」进行了一次心理学暗骰。");
    f.set("dice.rx.private", "{target}|{rate}");
    f.msg.senderName = "幸久";
    f.msg.atList = {"3000"};
    f.msg.extra["atNames"]["3000"] = "@流淌型小行星";
    Message player = f.msg;
    player.senderId = "3000";
    player.senderName = "流淌型小行星";
    player.atList.clear();
    player.extra = json::object();
    auto play = [&](const std::string& command) {
        player.content = command;
        f.router.handleMessage(player, Locale::kZhHans);
    };
    auto check = [&](const std::string& name, int rate, const std::string& command = ".rx") {
        adapter->sent.clear();
        const auto receipt = f.run(command);
        ASSERT_EQ(receipt, "幸久 为「" + name + "」进行了一次心理学暗骰。");
        ASSERT_EQ(adapter->sent.size(), size_t(1));
        ASSERT_EQ(adapter->sent.front().targetId, "1000");
        ASSERT_EQ(adapter->sent.front().content, name + "|" + std::to_string(rate));
    };

    check("流淌型小行星", 10);
    play(".nn Yuri");
    check("Yuri", 10);
    play(".pc new 星寻理");
    check("星寻理", 10);
    play(".pc untag");
    check("Yuri", 10);
    play(".pc tag 星寻理");
    play(".st 心理学47");
    ASSERT_EQ(f.cards.getAttrByName("3000", "星寻理", "心理学").value_or(-1), 47);
    check("星寻理", 47);
    play(".nn");
    play(".pc tag 星寻理");
    check("星寻理", 47);
    play(".pc new 雾岛");
    play(".st 心理学81");
    ASSERT_EQ(f.cards.getAttrByName("3000", "雾岛", "心理学").value_or(-1), 81);
    check("雾岛", 81);
    check("雾岛", 60, ".rx 60");
    play(".pc tag 星寻理");
    check("星寻理", 47);
    f.msg.targetId = "2001";
    check("流淌型小行星", 10);
    f.msg.targetId = "2000";
    play(".pc untag");
    check("流淌型小行星", 10);
}

TEST(OutcomeReplies, PsychologyUsesRealDefaultCardNamesAndIgnoresPlaceholders) {
    OutcomeFixture f;
    auto adapter = std::make_shared<OutcomePrivateAdapter>();
    f.adapters.registerAdapter(adapter);
    f.msg.atList = {"3000"};
    f.set("dice.rx.receipt", "{target}");
    f.set("dice.rx.private", "{target}|{rate}");
    f.cards.setValueByName("3000", "", "__Name", "角色卡");
    f.cards.setAttr("3000", f.msg.targetId, "心理学", 37);
    f.msg.content = ".rx";
    ASSERT_EQ(f.router.unresolvedMentionTarget(f.msg), "3000");
    f.msg.extra["atNames"]["3000"] = "@雾岛";
    ASSERT_EQ(f.run(".rx"), "雾岛");
    f.msg.extra.erase("atNames");
    f.cards.setValueByName("3000", "", "__Name", "星寻理[CQ:at,qq=all]{roll}");
    ASSERT_TRUE(f.router.unresolvedMentionTarget(f.msg).empty());
    ASSERT_EQ(f.run(".rx"), "星寻理［CQ:at,qq=all]{roll}");
    ASSERT_EQ(adapter->sent.back().content, "星寻理［CQ:at,qq=all]{roll}|37");
    ASSERT_EQ(f.router.pluginMentionName(f.msg, "3000"), "3000");
}

TEST(OutcomeReplies, OnlyUnknownMentionedPlayersNeedALookup) {
    OutcomeFixture f;
    auto adapter = std::make_shared<OutcomePrivateAdapter>(); f.adapters.registerAdapter(adapter);
    f.msg.atList = {"3000"};
    f.msg.content = ".rx 60";
    ASSERT_EQ(f.router.unresolvedMentionTarget(f.msg), "3000");
    f.msg.content = ".ra 心理学";
    ASSERT_EQ(f.router.unresolvedMentionTarget(f.msg), "3000");
    f.msg.content = ".help";
    ASSERT_TRUE(f.router.unresolvedMentionTarget(f.msg).empty());
    f.msg.content = ".RX";
    f.msg.type = MessageType::kPrivate;
    ASSERT_TRUE(f.router.unresolvedMentionTarget(f.msg).empty());
    f.msg.type = MessageType::kGroup;
    f.msg.atList = {"all", f.msg.selfId};
    ASSERT_TRUE(f.router.unresolvedMentionTarget(f.msg).empty());
    f.msg.atList = {"3000"};
    adapter->members = json::array({{{"user_id", 3000}, {"card", "雾岛"}}});
    ASSERT_TRUE(f.router.unresolvedMentionTarget(f.msg).empty());
    adapter->members.clear();
    f.msg.extra["atNames"]["3000"] = "雾岛";
    ASSERT_TRUE(f.router.unresolvedMentionTarget(f.msg).empty());
    f.msg.extra.erase("atNames");
    f.setting("rollEnabled", "0");
    ASSERT_TRUE(f.router.unresolvedMentionTarget(f.msg).empty());
    f.setting("rollEnabled", "1");
    f.setting("enabled", "0");
    ASSERT_TRUE(f.router.unresolvedMentionTarget(f.msg).empty());
}

TEST(OutcomeReplies, DelegatedRollReadsThePlayerAndWhispersOnlyToTheCaller) {
    OutcomeFixture f;
    ASSERT_TRUE(f.i18n.load());
    auto adapter = std::make_shared<OutcomePrivateAdapter>(); f.adapters.registerAdapter(adapter);
    f.msg.extra["card"] = "幸久";
    f.msg.addMention("3000", "@阿澈");
    f.cards.setAttr("1000", "2000", "侦查", 23);
    f.cards.setAttr("3000", "2000", "侦查", 77);
    f.set("dice.proxy_note", "{agent}|");
    f.family("standard", "|{nick}|{rate}");
    const auto check = f.run(".ra 侦查");
    ASSERT_TRUE(check.starts_with("<幸久>|standard:"));
    ASSERT_TRUE(check.ends_with("|<阿澈>|77"));
    ASSERT_EQ(f.router.takeCommandInfo().at("pcName").get<std::string>(), "阿澈");
    for (auto cmd : {".rh 1d6", ".h 1d6", ".rsh 1d6", ".rah 侦查", ".rch 侦查"}) {
        const auto count = adapter->sent.size();
        const auto out = f.run(cmd);
        ASSERT_TRUE(!f.router.isForAnotherBot(f.msg));
        ASSERT_TRUE(out.find("阿澈") != std::string::npos && out.find("77") == std::string::npos);
        ASSERT_EQ(adapter->sent.size(), count + 1);
        ASSERT_EQ(adapter->sent.back().targetId, "1000");
        ASSERT_TRUE(adapter->sent.back().content.find("阿澈") != std::string::npos);
        ASSERT_TRUE(f.router.takeCommandInfo().is_null());
    }
    ASSERT_TRUE(f.run(".pc show").find("阿澈") != std::string::npos);
    ASSERT_TRUE(f.run(".favor").find("阿澈") != std::string::npos);
    ASSERT_TRUE(!f.router.isForAnotherBot(f.msg));
    f.setting("dndMode", "1");
    f.cards.setAttr("3000", "2000", "力量", 16);
    f.set("dnd.rc.result", "D20|{nick}|{mod}");
    const auto receipt = f.run(".rch 力量");
    ASSERT_TRUE(receipt.find("阿澈") != std::string::npos && receipt.find("D20") == std::string::npos);
    ASSERT_EQ(adapter->sent.back().targetId, "1000");
    ASSERT_EQ(adapter->sent.back().content, "D20|<阿澈>|+3");
    ASSERT_TRUE(f.router.takeCommandInfo().is_null());
    f.cards.createCard("3000", "白夜");
    f.cards.bindCard("3000", "2000", "白夜");
    f.cards.setAttr("3000", "2000", "侦查", 81);
    ASSERT_TRUE(f.run(".ra 侦查").ends_with("|<白夜>|81"));
}

TEST(OutcomeReplies, TrustAndAdminUseOnlyTheCurrentBotsMasterAndShowTheTargetId) {
    OutcomeFixture f;
    ASSERT_TRUE(f.i18n.load());
    auto adapter = std::make_shared<OutcomePrivateAdapter>(); f.adapters.registerAdapter(adapter);
    adapter->members = json::array({{{"user_id", 3000}, {"card", "阿澈"}}});
    f.msg.addMention("3000", "阿澈");
    ASSERT_TRUE(f.run(".trust").find("阿澈") == std::string::npos);
    ASSERT_TRUE(!f.router.isForAnotherBot(f.msg));
    f.cfg.set<json>("dice/masters", json::array({json{{"platform", f.msg.platform}, {"id", "1000"},
                                                       {"adapter_id", f.msg.adapterId}}}));
    ASSERT_TRUE(f.run(".trust").find("阿澈(3000)") != std::string::npos);
    ASSERT_TRUE(f.run(".user trust").find("阿澈(3000)") != std::string::npos);
    ASSERT_TRUE(f.run(".admin add").find("阿澈(3000)") != std::string::npos);
    ASSERT_TRUE(!f.router.isForAnotherBot(f.msg));
    f.msg.atList.clear();
    f.msg.extra.erase("atNames");
    ASSERT_TRUE(f.run(".admin list").find("阿澈(3000)") != std::string::npos);
    f.msg.senderId = "3000";
    f.msg.addMention("1000", "幸久");
    ASSERT_EQ(f.run(".trust 1"), f.i18n.tr(Locale::kZhHans, "trust.target_higher"));
    f.msg.senderId = "1000";
    f.msg.atList = {"3000"};
    ASSERT_TRUE(f.run(".admin del").find("阿澈(3000)") != std::string::npos);
    f.msg.adapterId = "another-bot";
    ASSERT_EQ(f.run(".trust 2"), f.i18n.tr(Locale::kZhHans, "gate.no_perm"));
    ASSERT_EQ(f.run(".admin add"), f.i18n.tr(Locale::kZhHans, "gate.not_master"));
    f.msg.content = ".help";
    ASSERT_TRUE(f.router.isForAnotherBot(f.msg));
}

TEST(OutcomeReplies, OpposedChecksResolveEachSideOnItsOwnCard) {
    OutcomeFixture f;
    f.msg.extra["card"] = "幸久";
    f.msg.addMention("3000", "阿澈");
    f.cards.setAttr("1000", "2000", "侦查", 23);
    f.cards.setAttr("3000", "2000", "侦查", 77);
    f.cards.setAttr("3000", "2000", "聆听", 82);
    f.set("dice.proxy_note", "proxy");
    for (auto key : {"dice.rav.result", "dice.brp.resist"})
        f.set(key, "{la}|{va}|{lb}|{vb}");
    for (const std::string cmd : {".rav", ".rcv", ".bav"}) {
        ASSERT_EQ(f.run(cmd + " 侦查"), "<幸久> 侦查|23|<阿澈> 侦查|77");
        ASSERT_EQ(f.run(cmd + " 侦查 聆听"), "<幸久> 侦查|23|<阿澈> 聆听|82");
    }
    f.msg.atList.clear();
    ASSERT_EQ(f.run(".rav 侦查 50"), "侦查|23|50|50");
}

TEST(OutcomeReplies, HiddenPsychologyAndHiddenChecksNeverExposeGradeToGroup) {
    OutcomeFixture f;
    auto adapter = std::make_shared<OutcomePrivateAdapter>(); f.adapters.registerAdapter(adapter);
    f.family("psychology", "|{target}|{gid}"); f.family("standard");
    f.set("dice.rx.receipt", "receipt"); f.set("dice.check.hidden", "hidden");
    f.msg.atList = {"3000"};
    ASSERT_EQ(f.run(".rx 60"), "receipt");
    ASSERT_EQ(adapter->sent.size(), size_t(1));
    ASSERT_TRUE(adapter->sent[0].type == MessageType::kPrivate);
    ASSERT_EQ(adapter->sent[0].targetId, f.msg.senderId);
    ASSERT_TRUE(adapter->sent[0].content.starts_with("psychology:"));
    f.msg.atList.clear();
    ASSERT_EQ(f.run(".rah(50)60"), "hidden");
    ASSERT_EQ(adapter->sent.size(), size_t(2));
    ASSERT_EQ(adapter->sent[1].content, "standard:regular");
}

// A user's report: the standard failure text was customised, .sc used it and the
// reply no longer said how much SAN was lost. The standard text cannot know a
// family's own results, so a family that falls back to it gets its detail line.
TEST(OutcomeReplies, InheritedStandardTextKeepsTheFamilysOwnResults) {
    OutcomeFixture f;
    f.family("standard");
    f.set("dice.outcome_detail.sanity", "SAN|{loss}|{final}");
    f.set("dice.outcome_detail.sanity_noloss", "NOLOSS|{final}");
    for (int i = 0; i < 12; ++i) {
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "理智", 60);
        const auto lines = split(f.run(".sc 0/1"), '\n');
        ASSERT_EQ(lines.size(), size_t(2));
        ASSERT_TRUE(lines[0].starts_with("standard:"));
        const int left = f.cards.getAttr(f.msg.senderId, f.msg.targetId, "理智").value_or(-1);
        ASSERT_EQ(lines[1], left == 60 ? "NOLOSS|60" : "SAN|1|59");
    }
    f.set("dice.outcome_detail.growth", "GROW|{attr}|{final}");
    f.set("dice.outcome_detail.growth_unchanged", "SAME|{attr}");
    for (int i = 0; i < 12; ++i) {
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "侦查", 60);
        const auto grow = split(f.run(".en 侦查 60"), '\n');
        ASSERT_EQ(grow.size(), size_t(2));
        const int now = f.cards.getAttr(f.msg.senderId, f.msg.targetId, "侦查").value_or(-1);
        ASSERT_EQ(grow[1], now == 60 ? std::string("SAME|侦查") : "GROW|侦查|" + std::to_string(now));
    }
    f.set("dice.outcome_detail.opposed", "BOTH|{va}|{vb}");
    ASSERT_EQ(split(f.run(".rav 60 70"), '\n').back(), "BOTH|60|70");
    f.set("dice.outcome_detail.resist", "SIDES|{va}|{vb}");
    ASSERT_EQ(f.run(".bav 10000 1"), "standard:regular\nSIDES|10000|1");

    // The family's own text, or the original command text, needs nothing added.
    f.family("sanity");
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "理智", 60);
    ASSERT_EQ(split(f.run(".sc 0/1"), '\n').size(), size_t(1));
    for (const auto& grade : check_reply::families()[0].grades) f.i18n.clearOverride(Locale::kZhHans, check_reply::key("standard", grade));
    f.set("dice.outcome_detail.resist", "SIDES");
    ASSERT_EQ(f.run(".bav 10000 1").find("SIDES"), std::string::npos);
    // A standard text muted on purpose stays silent.
    const auto muted = weighted_templates::encode(json::array({{{"text", ""}, {"weight", 1}}}));
    f.set(check_reply::key("standard", "regular"), muted);
    ASSERT_EQ(f.run(".bav 10000 1"), "");
}

TEST(LegacyCheckText, DistinctSingleMultiLabelsAndPrefixOnlyOnce) {
    OutcomeFixture f; ASSERT_TRUE(f.i18n.load());
    f.set("dice.level.regular", "MULTI");
    f.set("dice.compat.check.single.regular", "SINGLE:{result}");
    f.set("dice.compat.check.prefix", "P:{attr}:");
    f.set("dice.compat.check.prefix_reason", "WHY:{reason}:{attr}:");
    ASSERT_EQ(f.run(".ra(50)侦查60"), "P:侦查:50/60 SINGLE:50");
    ASSERT_EQ(f.run(".ra 3#(50)侦查60"), "P:侦查:50/60 MULTI\n50/60 MULTI\n50/60 MULTI");
    ASSERT_EQ(f.run(".ra(50)侦查60 测试"), "WHY:测试:侦查:50/60 SINGLE:50");
    f.set(check_reply::key("standard", "regular"), "NEW");
    ASSERT_EQ(f.run(".ra 2#(50)侦查60"), "NEW\nNEW");
    f.set(check_reply::key("standard", "regular"), "NEW:{level}|{outcome}");
    ASSERT_EQ(f.run(".ra(50)侦查60"), "NEW:SINGLE:50|SINGLE:50");
    f.i18n.clearOverride(Locale::kZhHans, check_reply::key("standard", "regular"));
    f.set("dice.check.result", "NATIVE:{level}");
    ASSERT_EQ(f.run(".ra(50)侦查60"), "NATIVE:SINGLE:50");
}

TEST(LegacyCheckText, SanConditionsUseSameRollLossAndCardMutation) {
    OutcomeFixture f; ASSERT_TRUE(f.i18n.load());
    f.set("dice.level.regular", "PASS"); f.set("dice.level.failure", "FAIL"); f.set("dice.level.fumble", "FUMBLE");
    f.set("dice.compat.sanity.result",
        "{res}|{grade:rank?2={strSuccess}&1={strFailure}&0={strFumble}}|{case:loss?0=ZERO&else=LOSS:{change}}|{loss}|{final}");
    for (int i = 0; i < 20; ++i) {
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "理智", 60);
        const auto parts = split(f.run(".sc 0/1d6"));
        ASSERT_EQ(parts.size(), size_t(5));
        ASSERT_TRUE(parts[0].starts_with("1D100=")); ASSERT_TRUE(parts[0].ends_with("/60"));
        const int roll = std::stoi(parts[0].substr(6)), loss = std::stoi(parts[3]);
        ASSERT_EQ(parts[1], roll == 100 ? "FUMBLE" : roll > 60 ? "FAIL" : "PASS");
        if (roll == 100) ASSERT_EQ(loss, 6);
        else if (roll <= 60) ASSERT_EQ(loss, 0);
        else ASSERT_TRUE(loss >= 1 && loss <= 6);
        ASSERT_TRUE(loss == 0 ? parts[2] == "ZERO" : parts[2].starts_with("LOSS:"));
        ASSERT_EQ(std::stoi(parts[4]), 60 - loss);
        ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "理智").value_or(-1), 60 - loss);
    }
    for (const auto& grade : check_reply::families()[1].grades) f.set(check_reply::key("standard", grade), "NEW:{res}");
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "理智", 60);
    const auto result = f.run(".sc 0/1");
    ASSERT_TRUE(result.starts_with("NEW:")); ASSERT_TRUE(result.find("1D100") == std::string::npos);
}

TEST(LegacyCheckText, GrowthReferencesStayLiveWithNativeOutcomePrecedence) {
    OutcomeFixture f; ASSERT_TRUE(f.i18n.load());
    f.set("dice.compat.growth.base", "BASE:{attr}:{res}");
    f.set("dice.compat.growth.unchanged", "{strEnRoll}|UNCHANGED:{final}");
    f.set("dice.compat.growth.success", "{strEnRoll}|CHANGE:{change}|{final}");
    for (int i = 0; i < 12; ++i) {
        const auto result = f.run(".en 侦查100");
        ASSERT_TRUE(result.starts_with("BASE:侦查:1D100="));
        const auto parts = split(result);
        const int roll = std::stoi(parts[0].substr(parts[0].find('=') + 1));
        if (roll > 95) { ASSERT_EQ(parts.size(), size_t(3)); ASSERT_TRUE(std::stoi(parts[2]) > 100); }
        else { ASSERT_EQ(parts.size(), size_t(2)); ASSERT_EQ(parts[1], "UNCHANGED:100"); }
    }
    f.set("dice.compat.growth.base", "EDITED:{res}");
    ASSERT_TRUE(f.run(".en 侦查0+2").starts_with("EDITED:"));
    f.set(check_reply::key("growth", "regular"), "NEW:{final}");
    ASSERT_EQ(f.run(".en 侦查0+2"), "NEW:2");
    ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "侦查").value_or(-1), 2);
}

TEST(LegacyCheckText, SafeNestedMacrosReferencesEscapingAndNoUserCode) {
    const std::string grade = "{grade:rank?2=PASS&1=FAIL&0=FUMBLE}";
    for (int rank = 0; rank < 6; ++rank)
        ASSERT_EQ(I18n::previewTemplate(grade, {{"rank", std::to_string(rank)}}), rank == 0 ? "FUMBLE" : rank == 1 ? "FAIL" : "PASS");
    ASSERT_EQ(I18n::previewTemplate("{sample:{case:loss?0=ZERO&else=LOSS}|ZERO}", {{"loss", "0"}}), "ZERO");
    const std::string inserted = "{case:loss?0=not-code&else=no}";
    ASSERT_EQ(I18n::previewTemplate("{nick}", {{"nick", inserted}, {"loss", "0"}}), inserted);
    const std::string unsafe = "{js:throw 1}{py:print(1)}";
    ASSERT_EQ(I18n::previewTemplate(unsafe), unsafe);
    // Previews format a supported wait without blocking or executing scripts.
    ASSERT_EQ(I18n::previewTemplate("{wait:3000}" + unsafe), unsafe);
    OutcomeFixture f; ASSERT_TRUE(f.i18n.load());
    f.set("dice.level.regular", "*literal*");
    ASSERT_EQ(f.i18n.previewWithReferences(Locale::kZhHans, "**{nick}** {strSuccess}", {{"nick", "A*B"}}, ContentFormat::kMarkdown),
        "**A\\*B** \\*literal\\*");
    f.i18n.setPersonaBundles(42, Locale::kZhHans, {{"dice.level.regular", "PERSONA"}});
    {
        auto scope = f.i18n.scopedPersona(42);
        ASSERT_EQ(f.i18n.previewWithReferences(Locale::kZhHans, "{strSuccess}", {}, ContentFormat::kPlainText), "PERSONA");
    }
    f.set("dice.compat.growth.base", "{text:dice.compat.growth.base}");
    ASSERT_EQ(f.i18n.tr(Locale::kZhHans, "dice.compat.growth.base"), "");
    const auto preview = outbound::templatePreview({{"text", "{grade:rank?2={strSuccess}&0=NO}"}, {"args", {{"rank", "2"}}}}, &f.i18n);
    ASSERT_EQ(preview["onebot"].get<std::string>(), "*literal*");
}

TEST(OutcomeReplies, SelfRollAndStatusShareRealCardNameAndFallbacks) {
    OutcomeFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.msg.extra["card"] = "群名片";
    f.set("dice.roll.result", "{nick}|{name}|{pc}|{pcname}|{pcnamew}");
    f.cards.setAttr("1000", "2000", "理智", 51);
    auto check = [&](const std::string& name, const std::string& card) {
        const auto wrapped = "<" + name + ">";
        ASSERT_EQ(f.render(".r 1d6"), wrapped + "|" + wrapped + "|" + name + "|" + card + "|" +
                  (card.empty() ? std::string() : "<" + card + ">"));
        ASSERT_TRUE(f.render(".pc status").find(name) != std::string::npos);
    };
    check("群名片", "");
    f.run(".nn Yuri");
    f.cards.setValueByName("1000", "", "__Name", "角色卡");
    check("Yuri", "");
    f.cards.setValueByName("1000", "", "__Name", "旧卡真名");
    check("旧卡真名", "旧卡真名");
    f.run(".pc new 星寻理");
    f.cards.setAttr("1000", "2000", "理智", 48);
    check("星寻理", "星寻理");
    f.run(".pc untag");
    check("旧卡真名", "旧卡真名");
    f.cards.setValueByName("1000", "", "__Name", "角色卡");
    f.run(".nn");
    check("群名片", "");
    f.msg.extra.erase("card");
    check("玩家", "");
    f.msg.senderName.clear();
    check("1000", "");
    f.msg.platform = "qq_official";
    check("用户", "");
}

TEST(OutcomeReplies, DelegatedDndCheckUsesTargetsModifierWithAndWithoutThreshold) {
    OutcomeFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.setting("dndMode", "1");
    f.run(".pc new 幸久");
    f.cards.setAttr("1000", "2000", "力量", 8);
    f.cards.createCard("3000", "星寻理");
    f.cards.bindCard("3000", "2000", "星寻理");
    f.cards.setAttr("3000", "2000", "力量", 18);
    f.set("dice.proxy_note", "{agent}|");
    f.set("dnd.rdc.result", "{nick}|{pcname}|{detail}");
    f.msg.addMention("3000", "流淌型小行星");
    for (const auto* cmd : {".rdc 力量", ".rdc 力量 15", ".rdc 2# 力量 15"}) {
        const auto answer = f.render(cmd);
        ASSERT_FALSE(f.router.isForAnotherBot(f.msg));
        ASSERT_TRUE(answer.starts_with("<幸久>|<星寻理>|星寻理|D20+4="));
        ASSERT_TRUE(answer.find("D20-1") == std::string::npos);
    }
    f.family("dnd_check", "|{nick}|{mod}|{pcname}");
    ASSERT_TRUE(f.render(".rdc 力量 15").ends_with("|<星寻理>|4|星寻理"));
    f.msg.atList.clear();
    ASSERT_TRUE(f.render(".rdc 力量").starts_with("<幸久>|幸久|D20-1="));
}

TEST(OutcomeReplies, CharacterVariablesAndBarsFollowRollSubjectWhileActorStaysReal) {
    OutcomeFixture f;
    ASSERT_TRUE(f.i18n.load());
    auto adapter = std::make_shared<OutcomePrivateAdapter>(); f.adapters.registerAdapter(adapter);
    f.msg.extra["card"] = "发起人名片";
    f.run(".nn 幸久");
    f.run(".pc new KPCard");
    f.cards.setAttr("1000", "2000", "力量", 8);
    f.cards.setAttr("1000", "2000", "敏捷", 9);
    f.cards.createCard("3000", "星寻理");
    f.cards.bindCard("3000", "2000", "星寻理");
    f.cards.setAttr("3000", "2000", "力量", 18);
    f.cards.setAttr("3000", "2000", "侦查", 77);
    f.cards.setAttr("3000", "2000", "心理学", 47);
    f.msg.addMention("3000", "@流淌型小行星");
    const std::string fields = "{name}|{pcname}|{pcnamew}|{pc}|{char.力量}|{user}|{uid}|{card}|{qqnick}|[[bar:力量|{力量}|20]]";
    const std::string expected = "<星寻理>|星寻理|<星寻理>|星寻理|18|1000|1000|发起人名片|玩家|[[bar:力量|18|20]]";
    f.set("dice.proxy_note", "{agent}|");
    const std::string privateExpected = "<星寻理>|星寻理|<星寻理>|星寻理|18|1000|1000|发起人名片|玩家|力量 18/20";
    f.set("dice.roll.result", "{nick}|" + fields);
    f.set("dice.roll.hidden", "{nick}|" + fields);
    f.set("dice.check.hidden", "{nick}|" + fields);
    f.set("dice.pool.result", "{nick}|" + fields);
    f.family("standard", "|{nick}|{rate}|" + fields);
    f.family("sanity", "|{nick}|{rate}|" + fields);
    f.family("growth", "|{nick}|{rate}|" + fields);
    f.cards.setAttr("3000", "2000", "理智", 55);
    for (auto cmd : {".r 1d6", ".ra 侦查", ".rc 侦查", ".rb 侦查", ".rp 侦查", ".ba 侦查",
                     ".ra b 侦查", ".ra p 侦查", ".ww 3", ".dx 3", ".rdx 3", ".sc 0/0", ".en 侦查"}) {
        auto reply = f.render(cmd);
        ASSERT_TRUE(reply.starts_with("<KPCard>|"));
        ASSERT_TRUE(reply.ends_with(expected));
    }
    for (auto cmd : {".rh 1d6", ".h 1d6", ".rsh 1d6", ".rah 侦查", ".rch 侦查"}) {
        adapter->sent.clear();
        const auto reply = f.render(cmd);
        ASSERT_EQ(reply, "<KPCard>|<星寻理>|" + expected);
        ASSERT_EQ(adapter->sent.size(), size_t(1));
        ASSERT_EQ(adapter->sent.front().targetId, "1000");
        ASSERT_TRUE(adapter->sent.front().content.ends_with(privateExpected));
        ASSERT_TRUE(adapter->sent.front().content.find("{") == std::string::npos);
    }
    f.set("dice.rx.receipt", "{nick}|{target}|" + fields);
    f.family("psychology", "|{target}|{rate}|" + fields);
    ASSERT_EQ(f.render(".rx"), "幸久|星寻理|" + expected);
    ASSERT_TRUE(adapter->sent.back().content.ends_with("|星寻理|47|" + privateExpected));
    ASSERT_EQ(adapter->sent.back().targetId, "1000");
    f.set("dice.roll.result", "[[bar:敏捷|{敏捷}|20]]");
    ASSERT_EQ(f.render(".r 1d6"), "<KPCard>|[[bar:敏捷|{敏捷}|20]]");
    f.msg.atList.clear();
    ASSERT_EQ(f.render(".r 1d6"), "[[bar:敏捷|9|20]]");
    f.msg.addMention("3000", "流淌型小行星");
    f.cards.lockCard("3000", "2000", "r");
    f.set("dice.roll.result", "[[bar:力量|{力量}|20]]");
    ASSERT_EQ(f.render(".r 1d6"), "<KPCard>|[[bar:力量|{力量}|20]]");
    ASSERT_EQ(f.render(".pc show"), f.i18n.tr(Locale::kZhHans, "card.locked_r"));
}

TEST(OutcomeReplies, NestedNpcHiddenRollStaysPrivateToTheActor) {
    OutcomeFixture f;
    ASSERT_TRUE(f.i18n.load());
    auto adapter = std::make_shared<OutcomePrivateAdapter>(); f.adapters.registerAdapter(adapter);
    f.run(".pc new 主持人卡");
    f.cards.setAttr("1000", "2000", "力量", 8);
    f.run(".npc 守卫 st 力量18");
    f.set("dice.roll.result", "{nick}|{name}|{user}|{char.力量}|[[bar:力量|{力量}|20]]");
    const auto detail = "<守卫>|<守卫>|1000|18|[[bar:力量|18|20]]";
    ASSERT_TRUE(f.render(".npc 守卫 r 1d6").ends_with(detail));
    f.run(".alias 守卫出手 .npc 守卫 r 1d6");
    ASSERT_TRUE(f.render(".&守卫出手").ends_with(detail));
    const auto receipt = f.render(".npc 守卫 rh 1d6");
    ASSERT_TRUE(receipt.find(detail) == std::string::npos);
    ASSERT_EQ(adapter->sent.size(), size_t(1));
    ASSERT_EQ(adapter->sent.front().targetId, "1000");
    ASSERT_EQ(adapter->sent.front().content, "<守卫>|<守卫>|1000|18|力量 18/20");
    ASSERT_EQ(f.render(".r 1d6"), "<主持人卡>|<主持人卡>|1000|8|[[bar:力量|8|20]]");
}

TEST(OutcomeReplies, OpposedAndSingleRollsDoNotShareTheLastSelectedPlayer) {
    OutcomeFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.run(".pc new 主动方");
    f.cards.setAttr("1000", "2000", "侦查", 23);
    f.cards.createCard("3000", "被动方");
    f.cards.bindCard("3000", "2000", "被动方");
    f.cards.setAttr("3000", "2000", "侦查", 77);
    f.msg.addMention("3000", "昵称");
    f.family("opposed", "|{pcname}|{va}|{vb}|{la}|{lb}");
    f.family("resist", "|{pcname}|{va}|{vb}|{la}|{lb}");
    for (auto cmd : {".rav 侦查", ".rcv 侦查", ".bav 侦查"}) {
        const auto result = f.render(cmd);
        ASSERT_TRUE(result.ends_with("|主动方|23|77|<主动方> 侦查|<被动方> 侦查"));
    }
    f.set("dice.roll.result", "{name}|{pcname}|{char.侦查}");
    f.set("dice.proxy_note", "{agent}|");
    f.msg.content = ".r 1d6";
    ASSERT_TRUE(f.router.unresolvedMentionTarget(f.msg).empty());
    CommandRouter::ReplyContext context{f.msg};
    ASSERT_EQ(f.router.handleMessage(context, Locale::kZhHans), "<主动方>|<被动方>|被动方|77");
    f.msg.atList.clear();
    ASSERT_EQ(f.router.handleMessage(context, Locale::kZhHans), "<主动方>|主动方|23");
    f.msg.atList = {"3000"};
    f.set("pc.show", "{owner}|{name}|{pcname}|{char.侦查}|{user}");
    ASSERT_EQ(f.render(".pc show"), "昵称|被动方|被动方|77|1000");
    f.msg.targetId = "2001";
    f.cards.setAttr("3000", "2001", "侦查", 42);
    ASSERT_EQ(f.render(".r 1d6"), "<玩家>|<昵称>||42");
}
