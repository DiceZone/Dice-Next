#include "test_framework.h"
#include "core/command_router.h"
#include "core/plugin_command_priority.h"
#include "storage/group_account_settings.h"
#include "common/weighted_reply.h"
#include "core/reply/poke_reply.h"
#include "core/causal/causal_rule_manager.h"
#include "common/secure_random.h"

#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>

using namespace dice;

TEST(SecureRandom, UniformRejectionAndBothProviders) {
    int calls = 0;
    EXPECT_EQ(secure_random::below(6, [&]() -> uint64_t { return calls++ == 0 ? 0 : 7; }), 1u);
    EXPECT_EQ(calls, 2);
    for (auto source : {secure_random::Source::System, secure_random::Source::OpenSSL}) {
        secure_random::setSource(source);
        for (int i = 0; i < 200; ++i) {
            const auto die = secure_random::die(100);
            EXPECT_TRUE(die >= 1 && die <= 100);
        }
    }
    secure_random::setSource(secure_random::Source::System);
}

TEST(SecureRandom, UnavailableSourcesFallBackInsteadOfStoppingTheRoll) {
    using secure_random::Provider;
    secure_random::setSource(secure_random::Source::System);
    secure_random::setFailureInjectionForTest({true, false, false});
    EXPECT_TRUE(secure_random::die(20) >= 1);
    EXPECT_TRUE(secure_random::status().active == Provider::OpenSSL);
    secure_random::setSource(secure_random::Source::OpenSSL);
    secure_random::setFailureInjectionForTest({false, true, false});
    secure_random::word();
    EXPECT_TRUE(secure_random::status().active == Provider::System);
    const auto before = secure_random::status().fallbacks;
    secure_random::setFailureInjectionForTest({true, true, true});
    long long sum = 0;
    for (int i = 0; i < 6000; ++i) {
        const auto value = secure_random::die(6);
        EXPECT_TRUE(value >= 1 && value <= 6);
        sum += value;
    }
    EXPECT_TRUE(secure_random::status().active == Provider::Pseudo);
    EXPECT_TRUE(secure_random::status().fallbacks >= before + 6000);
    EXPECT_TRUE(sum > 6000 * 3 && sum < 6000 * 4);   // uniform mean 3.5
    secure_random::setSource(secure_random::Source::Hardware);
    secure_random::setFailureInjectionForTest({false, false, true});
    secure_random::word();
    EXPECT_TRUE(secure_random::status().active == Provider::System);
    secure_random::setFailureInjectionForTest({});
    secure_random::setSource(secure_random::Source::System);
    secure_random::word();
    EXPECT_TRUE(secure_random::status().active == Provider::System);
    EXPECT_TRUE(secure_random::parseSource("hardware") == secure_random::Source::Hardware);
    EXPECT_TRUE(secure_random::parseSource("bogus") == secure_random::Source::System);
    EXPECT_FALSE(secure_random::validSourceName("pseudo"));
}

namespace {

struct LegacyTestDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("dicenext-legacy-command-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    LegacyTestDir() {
        if (!std::filesystem::create_directory(path)) throw std::runtime_error("cannot create test directory");
    }
    ~LegacyTestDir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};

struct LegacyFixture {
    LegacyTestDir dir; // Destroyed after the database, including all SQLite sidecars.
    Database db;
    ConfigManager cfg{u8str(dir.path / "config")};
    DiceEngine engine{cfg};
    I18n i18n{u8str(std::filesystem::path(__FILE__).parent_path().parent_path() / "i18n")};
    LocaleResolver resolver{db, cfg};
    CharacterCardStore cards{db};
    CardDeck deck;
    AdapterManager adapters{db}; // No live adapters or network connections.
    CommandRouter router{db, cfg, engine, i18n, resolver, cards, deck, adapters};
    Message msg;

    explicit LegacyFixture(identity_email::Sender sender = {}, cloud_cards::Transport cloud = {})
        : router{db, cfg, engine, i18n, resolver, cards, deck, adapters, std::move(sender), std::move(cloud)} {
        if (!db.open(u8str(dir.path / "test.db"))) throw std::runtime_error("cannot open test database");
        cfg.resetDefault();
        msg.platform = "onebot_v11";
        msg.adapterId = "log-test";
        msg.selfId = "9000";
        msg.senderId = "1000";
        msg.senderName = "玩家";
        msg.targetId = "2000";
        msg.type = MessageType::kGroup;
        msg.extra = {{"role", "admin"}};
        setting("logTimerOff", "1");
    }
    void setting(const std::string& key, const std::string& value) {
        setAccountGroupSetting(*db.getStorage(), msg.adapterId, msg.platform,
            msg.targetId, msg.targetId, key, value);
    }
    std::string run(const std::string& content) {
        msg.content = content;
        return router.handleMessage(msg, Locale::kZhHans);
    }
    auto messages() {
        return db.getLogStorage()->get_all<GameLogMessageRow>(sqlite_orm::order_by(&GameLogMessageRow::id));
    }
    auto logs() { return db.getLogStorage()->get_all<GameLogRow>(); }
    void master() {
        cfg.set<json>("dice/masters", json::array({{
            {"platform", msg.platform}, {"adapter_id", msg.adapterId}, {"id", msg.senderId}
        }}));
    }
};

TEST(GroupLicense, IsolatedAndDoesNotExemptFromCleanupOrBypassDenials) {
    LegacyFixture f;
    f.cfg.set<bool>("dice/whitelist_only", true);
    f.msg.content = ".authorize";
    auto ask = [&] { return f.router.handleGroupAuthorization(f.msg, Locale::kZhHans).value_or("unhandled"); };
    ASSERT_EQ(ask(), "unhandled");
    f.cfg.set<bool>("events/group_license_command", true);
    f.master();
    ASSERT_TRUE(!ask().empty());
    ASSERT_FALSE(f.router.isBlocked(f.msg));
    ASSERT_FALSE(f.router.groupCleanupProtected(f.msg.platform, f.msg.targetId, f.msg.adapterId));
    auto other = f.msg; other.adapterId = "another-account";
    ASSERT_TRUE(f.router.isBlocked(other));
    f.setting("locked", "1");
    ASSERT_EQ(ask(), "");
    f.setting("locked", "0");
    BanlistRow banned; banned.targetId = f.msg.targetId; banned.targetType = 1; banned.listType = 0;
    f.db.getStorage()->insert(banned);
    ASSERT_TRUE(f.router.isBlocked(f.msg));
    ASSERT_EQ(ask(), "");
}

class BindingAdapter : public IAdapter {
public:
    std::mutex mu; std::condition_variable cv; bool replied = false;
    std::string id() const override { return "log-test"; }
    std::string name() const override { return id(); }
    std::string platform() const override { return "qq_official"; }
    std::string version() const override { return "test"; }
    bool configure(const json&) override { return true; }
    bool start() override { return true; }
    void stop() override {}
    bool isConnected() const override { return true; }
    std::string lastError() const override { return {}; }
    void sendMessage(const Message&) override {}
    void sendReply(const Message&, const std::string&) override {
        std::lock_guard lock(mu); replied = true; cv.notify_all();
    }
    void onMessage(MessageCallback) override {}
    std::string getLoginId() const override { return "9000"; }
    std::string getLoginName() const override { return "骰娘"; }
    std::string getGroupName(const std::string&) const override { return {}; }
    std::vector<std::string> getGroupMemberList(const std::string&) const override { return {}; }
    bool isGroupAdmin(const std::string&, const std::string&) const override { return false; }
    bool isGroupOwner(const std::string&, const std::string&) const override { return false; }
    void setGroupKick(const std::string&, const std::string&) override {}
    void setGroupBan(const std::string&, const std::string&, int) override {}
};

// A lock regression must fail in bounded time instead of hanging the CI runner.
struct RuleReloadDeadline {
    std::mutex mutex;
    std::condition_variable cv;
    bool finished = false;
    std::thread watchdog{[this] {
        std::unique_lock lock(mutex);
        if (!cv.wait_for(lock, std::chrono::seconds(20), [&] { return finished; })) {
            std::cerr << "RuleReload: possible recursive rulesLock deadlock\n";
            std::abort();
        }
    }};
    ~RuleReloadDeadline() {
        { std::lock_guard lock(mutex); finished = true; }
        cv.notify_all();
        watchdog.join();
    }
};

struct RuleReloadDirectory {
    std::filesystem::path previous = std::filesystem::current_path();
    explicit RuleReloadDirectory(const std::filesystem::path& path) {
        std::filesystem::current_path(path);
    }
    ~RuleReloadDirectory() {
        CommandRouter::reloadJsGameSystems({});
        CommandRouter::reloadRulePacks({});
        std::filesystem::current_path(previous);
    }
};

struct SessionDeckFixture : LegacyFixture {
    std::map<std::pair<std::string, std::string>, std::string> conf;
    bool failWrites = false;
    SessionDeckFixture() {
        router.setGameConf({
            [this](const auto& scope, const auto& key) { const auto it = conf.find({scope,key}); return it == conf.end() ? std::string() : it->second; },
            [this](const auto& scope, const auto& key, const auto& value) { if (value.empty()) conf.erase({scope,key}); else conf[{scope,key}] = value; },
            [this](const auto& scope) { std::vector<std::pair<std::string,std::string>> values;
                for (const auto& [address,value] : conf) if (address.first == scope) values.emplace_back(address.second,value); return values; },
            [this](const auto& scope, const auto& key, const auto& value) { if (failWrites) return false; conf[{scope,key}] = value; return true; },
        });
        i18n.setOverride(Locale::kZhHans,"deck.result","{res}");
        i18n.setOverride(Locale::kZhHans,"deck.session_exhausted","EMPTY:{name}");
        i18n.setOverride(Locale::kZhHans,"deck.session_invalid","INVALID:{reason}");
        const auto directory = dir.path / "decks"; std::filesystem::create_directory(directory);
        { std::ofstream out(directory / "public.json"); out << R"({"X":["public"],"CopySource":["::2::copied","other"]})"; }
        deck.loadDir(u8str(directory));
    }
    std::string scope() { return "game:session:" + conf[{"game:" + msg.targetId,"__session"}]; }
    json decks() { const auto value = conf[{scope(),"__decks"}]; return json::parse(value.empty() ? "{}" : value); }
};
} // namespace

TEST(LegacyTemplateContext, SetCardinalityAndIdentityRespectCurrentAccount) {
    SessionDeckFixture f; f.master();
    ASSERT_EQ(f.router.templateIdentity(f.msg,"uid"), "玩家(1000)");
    ASSERT_EQ(f.router.templateIdentity(f.msg,"gid"), "群(2000)");
    ASSERT_EQ(f.router.templateIdentity(f.msg,"master"), "玩家(1000)");
    f.cfg.set<json>("dice/masters",json::array({{{"platform","qq_official"},{"id","secret-other-platform"}}}));
    ASSERT_EQ(f.router.templateIdentity(f.msg,"master"), "[无主]");
    ASSERT_EQ(f.router.templateIdentity(f.msg,"self"), "骰娘(9000)");
    ASSERT_EQ(f.router.templateIdentity(f.msg,"uid=123"), "用户[123]");
    f.run(".game new typed");
    f.conf[{f.scope(),"__pls"}] = "[10001,10002,\"10001\"]";
    ASSERT_EQ(f.router.templateContextLength(f.msg,"game.pls").value_or(999), size_t(2));
    ASSERT_EQ(f.router.renderReplyWithGroups(f.msg,"{len:game.pls}/{print:master}",{}), "2/[无主]");
    f.i18n.setOverride(Locale::kZhHans,"dice.roll.result","{len:game.pls}/{print:self}/{var:n=2}{grade:n?0=LOW&2=HIGH}");
    ASSERT_EQ(f.run(".r1d1"), "2/骰娘(9000)/HIGH");
    f.msg.type = MessageType::kPrivate;
    ASSERT_EQ(f.router.templateIdentity(f.msg,"gid"), "私聊");
    ASSERT_EQ(f.router.templateContextLength(f.msg,"game.pls").value_or(999),size_t(0));
}

TEST(SessionDeckCommands, LuaAndNativeDrawsShareDepletionWithoutChangingGroupTempDecks) {
    SessionDeckFixture f;
    f.run(".game new first");
    ASSERT_EQ(f.run(".deck new X temporary"), std::string("deck.temp_new"));
    ASSERT_EQ(f.run(".deck session new X a/b"), std::string("deck.session_created"));
    const auto one = f.router.legacyDrawDeck(f.msg, "x"); ASSERT_TRUE(one == "a" || one == "b");
    const auto two = f.run(".draw X"); ASSERT_TRUE(two == "a" || two == "b"); ASSERT_TRUE(one != two);
    ASSERT_EQ(f.run(".draw X"), std::string("EMPTY:X"));
    ASSERT_EQ(f.decks()["X"]["size"], 0);
    ASSERT_EQ(f.run(".deck session reset x"), std::string("deck.session_reset"));
    const auto batch = f.run(".draw3 X"); ASSERT_TRUE(batch == "a\nb" || batch == "b\na");
    ASSERT_EQ(f.decks()["X"]["size"], 0);
    ASSERT_EQ(f.run(".deck session del X"), std::string("deck.session_deleted"));
    ASSERT_EQ(f.run(".draw X"), std::string("temporary"));
    ASSERT_EQ(f.run(".draw X"), std::string("temporary")); // existing with-replacement behavior
    ASSERT_EQ(f.router.legacyDrawDeck(f.msg,"X"), std::string("public"));
}

TEST(SessionDeckCommands, RangeGeneratorsKeepPermissionsAndExistingDefaults) {
    SessionDeckFixture f;
    f.run(".game new range-test");
    ASSERT_EQ(f.run(".deck session range Numbers 1 5 2"), std::string("deck.session_created"));
    ASSERT_TRUE(f.decks()["Numbers"]["literal"].get<bool>());
    ASSERT_EQ(f.decks()["Numbers"]["size"].get<int>(), 3);
    std::set<std::string> seen;
    for (int i = 0; i < 3; ++i) seen.insert(f.run(".draw Numbers"));
    ASSERT_TRUE(seen == std::set<std::string>({"1","3","5"}));
    ASSERT_EQ(f.run(".draw Numbers"), "EMPTY:Numbers");
    ASSERT_EQ(f.run(".deck session reset Numbers"), std::string("deck.session_reset"));
    ASSERT_EQ(f.decks()["Numbers"]["size"].get<int>(), 3);
    const auto before = f.decks();
    ASSERT_TRUE(f.run(".deck session range Bad 1 9 0").starts_with("INVALID:"));
    ASSERT_TRUE(f.run(".deck session members Missing").starts_with("INVALID:"));
    ASSERT_TRUE(f.decks() == before);
    f.msg.senderId = "other"; f.msg.extra = {{"role","member"}};
    ASSERT_EQ(f.run(".deck session range Unauthorized 1 3"), "game.not_master");
    ASSERT_TRUE(f.decks() == before);
}

TEST(SessionDeckCommands, MemberSnapshotsUseOnlyTheCurrentAccountAndKeepNamesLiteral) {
    class MemberCacheAdapter final : public IAdapter {
    public:
        std::string id() const override { return "log-test"; }
        std::string name() const override { return id(); }
        std::string platform() const override { return "onebot_v11"; }
        std::string version() const override { return "offline"; }
        bool configure(const json&) override { return true; }
        bool start() override { throw std::runtime_error("test adapters must never start"); }
        void stop() override {}
        bool isConnected() const override { return true; }
        std::string lastError() const override { return {}; }
        void sendMessage(const Message&) override {}
        void sendReply(const Message&,const std::string&) override {}
        void onMessage(MessageCallback) override {}
        std::string getLoginId() const override { return "9000"; }
        std::string getLoginName() const override { return "bot"; }
        std::string getGroupName(const std::string&) const override { return "offline"; }
        std::vector<std::string> getGroupMemberList(const std::string&) const override { return {"123","123"}; }
        std::string getUserName(const std::string&, const std::string&) const override { throw std::runtime_error("must not request user refresh"); }
        std::string cachedUserName(const std::string&, const std::string&) const override { return "::999999::{ran:9~9}[CQ:at,qq=all]"; }
        bool isGroupAdmin(const std::string&,const std::string&) const override { return false; }
        bool isGroupOwner(const std::string&,const std::string&) const override { return false; }
        void setGroupKick(const std::string&,const std::string&) override {}
        void setGroupBan(const std::string&,const std::string&,int) override {}
    };
    SessionDeckFixture f;
    f.adapters.registerAdapter(std::make_shared<MemberCacheAdapter>());
    f.run(".game new members-test");
    ASSERT_EQ(f.run(".deck session members People"), std::string("deck.session_created"));
    ASSERT_EQ(f.decks()["People"]["size"].get<int>(), 1);
    ASSERT_EQ(f.run(".draw People"), "::999999::{ran:9~9}［CQ:at,qq=all](123)");
    f.msg.adapterId = "missing-account";
    ASSERT_TRUE(f.run(".deck session members Another").starts_with("INVALID:"));
}

TEST(SessionDeckCommands, SharedAreasShareAPoolAndDifferentSessionsRemainIndependent) {
    SessionDeckFixture f;
    f.run(".game new shared"); f.run(".deck session new X first/second");
    const auto originalScope = f.scope(); const auto index = json::parse(f.conf[{"game:index","sessions"}]);
    const auto code = index.begin().key();
    const auto one = f.router.legacyDrawDeck(f.msg,"X");
    f.msg.targetId = "3000"; ASSERT_EQ(f.run(".game open " + code), std::string("game.area_open"));
    ASSERT_EQ(f.scope(), originalScope);
    const auto two = f.router.legacyDrawDeck(f.msg,"X"); ASSERT_TRUE(one != two);
    ASSERT_EQ(f.router.legacyDrawDeck(f.msg,"X"), std::string("EMPTY:X"));
    f.msg.targetId = "4000"; f.run(".game new independent"); f.run(".deck session new X other");
    ASSERT_EQ(f.run(".draw X"), std::string("other"));
    ASSERT_EQ(json::parse(f.conf[{originalScope,"__decks"}])["X"]["size"], 0);
    f.msg.targetId = "3000"; f.run(".game close");
    ASSERT_EQ(f.router.legacyDrawDeck(f.msg,"X"), std::string("public"));
}

TEST(SessionDeckCommands, SourceGatesAndTypedClosedStateCannotConsumeAHiddenPool) {
    SessionDeckFixture f; f.run(".game new first"); f.run(".deck session new X private");
    const auto scope=f.scope();
    f.conf[{scope,"__closed"}]=legacy_conf::encode(false);
    f.setting("enabled","0"); ASSERT_TRUE(f.router.legacyDrawDeck(f.msg,"X").empty()); ASSERT_EQ(f.decks()["X"]["size"],1);
    f.setting("enabled","1"); f.setting("pluginEnabled","0");
    ASSERT_TRUE(f.router.legacyDrawDeck(f.msg,"X").empty()); ASSERT_EQ(f.decks()["X"]["size"],1);
    f.setting("pluginEnabled","1"); f.conf[{scope,"__closed"}]=legacy_conf::encode(std::string("false"));
    ASSERT_EQ(f.router.legacyDrawDeck(f.msg,"X"),std::string("public")); ASSERT_EQ(f.decks()["X"]["size"],1);
    f.conf[{scope,"__closed"}]=legacy_conf::encode(false);
    ASSERT_EQ(f.router.legacyDrawDeck(f.msg,"X"),std::string("private")); ASSERT_EQ(f.decks()["X"]["size"],0);
}

TEST(SessionDeckCommands, ArchivedImportsKeepRemainingCardsAndFailedWritesNeverConsumeThem) {
    SessionDeckFixture f; f.run(".game new old");
    const auto scope = f.scope();
    f.conf[{scope,"__legacy_decks"}] = R"({"X":{"meta":["spent","remaining"],"idxs":[1,0],"size":1}})";
    f.failWrites = true;
    ASSERT_TRUE(f.router.legacyDrawDeck(f.msg,"X").find("INVALID:") == 0);
    ASSERT_TRUE((f.conf[{scope,"__decks"}]).empty());
    f.failWrites = false;
    ASSERT_EQ(f.router.legacyDrawDeck(f.msg,"X"), std::string("remaining"));
    ASSERT_EQ(f.decks()["X"]["size"], 0);
    f.run(".deck session reset X"); f.failWrites = true;
    ASSERT_EQ(f.router.legacyDrawDeck(f.msg,"X"), std::string("deck.session_save_failed"));
    ASSERT_EQ(f.decks()["X"]["size"], 2);
    f.failWrites = false;
    f.conf[{scope,"__decks"}] = R"({"X":{"meta":["bad"],"idxs":[1],"size":1}})";
    ASSERT_TRUE(f.run(".draw X").find("INVALID:") == 0);
    ASSERT_EQ(f.run(".deck session clr"), std::string("deck.session_cleared"));
    ASSERT_TRUE(f.decks().empty());
}

TEST(SessionDeckCommands, CopyingIsExplicitPermissionsArePreservedAndConcurrentDrawsAreUnique) {
    RuleReloadDeadline deadline;
    SessionDeckFixture f; f.run(".game new first");
    f.msg.senderId = "ordinary"; f.msg.extra["role"] = "member";
    ASSERT_EQ(f.run(".deck session new X unauthorized"), std::string("game.not_master"));
    ASSERT_EQ(f.run(".deck session from X CopySource"), std::string("game.not_master"));
    ASSERT_TRUE(f.decks().empty());
    f.msg.senderId = "1000";
    ASSERT_EQ(f.run(".deck session from Copy CopySource"), std::string("deck.session_created"));
    ASSERT_EQ(f.decks()["Copy"]["size"], 3);
    ASSERT_EQ(f.deck.entries("CopySource")->at(0), std::string("::2::copied"));
    std::vector<std::string> cards; for (int i=0;i<80;++i) cards.push_back(std::to_string(i));
    std::string error; f.conf[{f.scope(),"__decks"}] = json({{"X",session_deck::create(cards,{},error)}}).dump();
    const auto message = f.msg;
    std::mutex mutex; std::set<std::string> results; std::vector<std::thread> workers;
    for (int worker=0;worker<4;++worker) workers.emplace_back([&] {
        for (int i=0;i<20;++i) {
            const auto result=f.router.legacyDrawDeck(message,"X");
            std::lock_guard lock(mutex); results.insert(result);
        }
    });
    for (auto& worker:workers) worker.join();
    ASSERT_EQ(results.size(),size_t(80)); ASSERT_EQ(f.decks()["X"]["size"],0);
    ASSERT_EQ(f.router.legacyDrawDeck(message,"X"),std::string("EMPTY:X"));
}

TEST(LegacyHooks, GameOverClosesLogsBeforeCallingHooksWithoutHoldingTheGameMutex) {
    RuleReloadDeadline deadline;
    SessionDeckFixture f; f.run(".game new original"); f.run(".log new synthetic");
    int hooks=0; bool closedBeforeHook=false;
    f.router.setLegacyLogEndHook([&](const Message& source,int id) {
        ++hooks;
        closedBeforeHook=f.db.getLogStorage()->get<GameLogRow>(id).status==2;
        Message nested=source; nested.content=".game new from-hook";
        f.router.handleMessage(nested,Locale::kZhHans); // would deadlock if game mutex were held
        return true;
    });
    f.run(".game over"); ASSERT_EQ(hooks,1); ASSERT_TRUE(closedBeforeHook);
    ASSERT_EQ((f.conf[{f.scope(),"__name"}]),std::string("from-hook"));
    ASSERT_FALSE(f.router.isLogRecording(f.msg));
}

TEST(LegacyHooks, LogEndHookCannotPreventClosingTheLog) {
    LegacyFixture f;
    int ended = 0;
    f.router.setLegacyLogEndHook([&](const Message&, int id) { ended = id; return true; });
    ASSERT_EQ(f.run(".log new synthetic"), std::string("log.new"));
    ASSERT_EQ(f.run(".log end"), std::string("log.ended"));
    ASSERT_TRUE(ended > 0);
    ASSERT_EQ(f.logs().front().status, 2);
    ASSERT_FALSE(f.router.isLogRecording(f.msg));
}

TEST(LegacyHooks, MessageAndTapeStageCannotBypassHostControls) {
    LegacyFixture f;
    int calls = 0;
    f.router.setLegacyMessageStage([&](const Message&) -> std::optional<std::string> {
        ++calls;
        f.router.rememberProcessingSources({{"Lua 插件", "Synthetic", "", "Message"}});
        return "handled-by-legacy";
    });
    ASSERT_EQ(f.run("plain message"), std::string("handled-by-legacy"));
    ASSERT_EQ(f.run(".r1"), std::string("handled-by-legacy"));
    ASSERT_TRUE(f.router.lastShortcutHandled());
    ASSERT_TRUE(f.router.lastShortcutWasPlugin());
    ASSERT_EQ(f.router.lastProcessingSources().front().name, std::string("Synthetic"));
    f.run(".help r"); ASSERT_EQ(calls, 2);
    f.run(".bot"); ASSERT_EQ(calls, 2);
    f.setting("enabled", "0"); f.run("plain message"); ASSERT_EQ(calls, 2);
    f.setting("enabled", "1"); f.setting("locked", "1"); f.run("plain message"); ASSERT_EQ(calls, 2);
    f.setting("locked", "0"); f.setting("pluginEnabled", "0"); f.run("plain message"); ASSERT_EQ(calls, 2);
    f.setting("pluginEnabled", "1");
    f.cfg.set<json>("dice/censor", {{"enabled", true}, {"words", {{"sensitive-test-marker", "Danger"}}}});
    f.router.reloadSensitiveWordRules();
    f.run(".r sensitive-test-marker"); ASSERT_EQ(calls, 2);
}

TEST(RuleReload, XmlNumericModelsLoadWithStablePriorityAndDoNotRunScripts) {
    LegacyFixture f; RuleReloadDirectory cwd(f.dir.path);
    std::filesystem::create_directories("data/mod/a/model/nested");
    std::filesystem::create_directories("data/mod/z/model");
    { std::ofstream out("data/mod_order.json"); out << "[\"z\",\"a\"]"; }
    { std::ofstream out("data/mod/z/model/Z.xml"); out << "<model><property><any name='SyntheticDerived' alias='SyntheticAlias' text='javascript'>1</any></property></model>"; }
    { std::ofstream out("data/mod/a/model/nested/A.xml"); out << "<model><script>never_execute()</script><property><any name = 'SyntheticDerived' alias = 'SyntheticAlias' text='javascript'>Math.floor(9/2-5)</any></property></model>"; }
    ASSERT_TRUE(CommandRouter::loadModelTemplates() >= 2);
    ASSERT_EQ(f.router.aiGetAttr(f.msg, "SyntheticAlias").value_or(-999), -1);
    std::filesystem::rename("data/mod/a", "data/mod/a.disabled");
    CommandRouter::loadModelTemplates();
    ASSERT_EQ(f.router.aiGetAttr(f.msg, "SyntheticAlias").value_or(-999), 1);
}

TEST(RuleReload, UploadDisableEnableAndDeleteRestoreAliasesAndSkillDefaults) {
    RuleReloadDeadline deadline;
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    RuleReloadDirectory cwd(f.dir.path);
    // First reload also exercises lazy initialization under the exclusive lock.
    ASSERT_EQ(CommandRouter::reloadRulePacks({}), 0);
    ASSERT_TRUE(f.run(".ra(1) 急救").find("/30") != std::string::npos);

    std::filesystem::create_directory("rules");
    const auto file = std::filesystem::path("rules/reload-test.json");
    { std::ofstream out(file); out << R"({"name":"reload-test","alias":{"急救":["reloadaid"]},"defaults":{"reloadaid":77},"computed":{"reloadcomputed":"体质*2"}})"; }
    ASSERT_EQ(CommandRouter::reloadRulePacks({"rules"}), 1);
    ASSERT_EQ(CommandRouter::rulePacks().front().computedCount, 1);
    ASSERT_EQ(CharacterCardStore::canonical("reloadaid"), std::string("急救"));
    ASSERT_TRUE(f.run(".ra(1) reloadaid").find("/77") != std::string::npos);
    ASSERT_TRUE(f.run(".ra(1) 急救").find("/77") != std::string::npos);

    std::filesystem::rename(file, "rules/reload-test.json.disabled");
    ASSERT_EQ(CommandRouter::reloadRulePacks({"rules"}), 1);
    ASSERT_FALSE(CommandRouter::rulePacks().front().enabled);
    // A disabled pack still reports how many formulas it holds.
    ASSERT_EQ(CommandRouter::rulePacks().front().computedCount, 1);
    ASSERT_EQ(CharacterCardStore::canonical("reloadaid"), std::string("reloadaid"));
    ASSERT_TRUE(f.run(".ra(1) 急救").find("/30") != std::string::npos);
    std::filesystem::rename("rules/reload-test.json.disabled", file);
    ASSERT_EQ(CommandRouter::reloadRulePacks({"rules"}), 1);
    ASSERT_TRUE(f.run(".ra(1) reloadaid").find("/77") != std::string::npos);

    ASSERT_TRUE(std::filesystem::remove(file));
    ASSERT_EQ(CommandRouter::reloadRulePacks({"rules"}), 0);
    ASSERT_EQ(CharacterCardStore::canonical("reloadaid"), std::string("reloadaid"));
    ASSERT_TRUE(f.run(".ra(1) 急救").find("/30") != std::string::npos);
    ASSERT_FALSE(f.run(".r 1").empty());
}

TEST(RuleReload, JsTemplatesWaitForReadersAndConcurrentDefaultChecksRemainUsable) {
    RuleReloadDeadline deadline;
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    RuleReloadDirectory cwd(f.dir.path);
    CommandRouter::reloadRulePacks({});

    std::shared_lock reader(rulesLock());
    std::promise<void> started;
    auto writer = std::async(std::launch::async, [&] {
        started.set_value();
        CommandRouter::reloadJsGameSystems({{"reload.js", R"({"alias":{"生命值":["reloadhp"]},"defaultsComputed":{"闪避":"敏捷/2"}})"}});
    });
    started.get_future().wait();
    const auto state = writer.wait_for(std::chrono::milliseconds(50));
    reader.unlock(); // Release before assertions or future destruction.
    writer.get();
    ASSERT_TRUE(state == std::future_status::timeout);
    ASSERT_EQ(CharacterCardStore::canonical("reloadhp"), std::string("生命值"));

    auto checks = std::async(std::launch::async, [&] {
        for (int i = 0; i < 100; ++i)
            if (f.run(".ra(1) 急救").find("/30") == std::string::npos) return false;
        return true;
    });
    for (int i = 0; i < 30; ++i) {
        CommandRouter::reloadRulePacks({});
        CommandRouter::reloadJsGameSystems({});
    }
    ASSERT_TRUE(checks.get());
}

TEST(LegacyMod, GlobalManagementIsNotTheGroupPluginSwitch) {
    LegacyFixture f;
    std::vector<CommandRouter::ModEntry> mods = {
        {"demo", "Demo", "author", "1.0", "brief", true, false, true, 2, 3, 1}
    };
    std::vector<std::string> actions;
    f.router.setModProvider([&]() { return mods; },
        [&](const std::string& action, const std::string& name, std::string&) {
            actions.push_back(action + ":" + name);
            if (action == "off") mods[0].enabled = false;
            if (action == "on") mods[0].enabled = true;
            return true;
        });
    f.run(".mod off demo");  // Group admin is not a global mod administrator.
    ASSERT_TRUE(actions.empty());
    f.master();
    f.run(".mod off demo");
    ASSERT_EQ(actions.size(), static_cast<size_t>(1));
    ASSERT_EQ(actions.back(), std::string("off:demo"));
    ASSERT_FALSE(mods[0].enabled);
    f.run(".mod Demo on");
    ASSERT_EQ(actions.back(), std::string("on:demo"));
    ASSERT_TRUE(mods[0].enabled);
    const auto count = actions.size();
    f.run(".mod on demo");
    f.run(".mod off missing");
    f.run(".mod get demo");
    ASSERT_EQ(actions.size(), count);
    f.run(".mod reload demo");
    ASSERT_EQ(actions.back(), std::string("reload:demo"));
    f.run(".mod del demo");
    ASSERT_EQ(actions.back(), std::string("delete:demo"));
}

TEST(RuntimeDiagnostics, NotificationErrorReentryAndConcurrentErrorsDoNotDeadlock) {
    RuleReloadDeadline deadline;
    std::atomic<int> delivered{0};
    std::shared_ptr<notice::ErrorNotifySink> sink;
    const spdlog::details::log_msg error{{}, "diagnostic-test", spdlog::level::err, "notification failure"};
    sink = std::make_shared<notice::ErrorNotifySink>([&](const auto&) {
        ++delivered;
        sink->log(error); // An adapter/send failure logs while sending the first notification.
    });
    sink->log(error);
    std::vector<std::thread> workers;
    for (int i = 0; i < 8; ++i) workers.emplace_back([&] { sink->log(error); });
    for (auto& worker : workers) worker.join();
    ASSERT_EQ(delivered.load(), 1);
}

TEST(RuntimeDiagnostics, FailedMessageAndEventHandlersDoNotTerminateAdapterDispatch) {
    LegacyFixture f;
    int messages = 0, events = 0;
    f.adapters.onMessage([](const Message&) { throw std::runtime_error("diagnostic message failure"); });
    f.adapters.onMessage([&](const Message&) { ++messages; });
    f.adapters.routeMessage(f.msg);
    BotEvent event;
    event.platform = "onebot_v11"; event.adapterId = "test";
    f.adapters.onEvent([](const BotEvent&) { throw 7; });
    f.adapters.onEvent([&](const BotEvent&) { ++events; });
    f.adapters.routeEvent(event);
    ASSERT_EQ(messages, 1);
    ASSERT_EQ(events, 1);
}

TEST(IdentityBind, EmailFlowBindsOnlyTheRequestingNativeIdentityOnAllSupportedPlatforms) {
    for (const auto* platform : {"qq_official", "discord", "kook"}) {
        std::string deliveredCode, recipient;
        auto adapter = std::make_shared<BindingAdapter>();
        LegacyFixture f{[&](const json&, const std::string& to, const std::string& body) {
            std::lock_guard lock(adapter->mu); recipient = to;
            std::istringstream input(body.substr(body.find(".bind confirm ")));
            std::string cmd, sub; input >> cmd >> sub >> deliveredCode; return true;
        }};
        f.adapters.registerAdapter(adapter);
        f.cfg.set<json>("identity_email", {{"enabled", true}, {"host", "smtp.example.com"}, {"port", 465}, {"ssl", true},
            {"user", "dice@example.com"}, {"pass", "test-only"}, {"from", "dice@example.com"}});
        f.msg.platform = platform; f.msg.type = MessageType::kPrivate;
        auto& store = identity::BindingStore::instance();
        const bool official = f.msg.platform == "qq_official";
        const auto setNative = [&](const std::string& native) {
            f.msg.senderId = official ? store.observeOfficial(f.db, "test", native, identity::Kind::User)
                : store.observeVirtual(f.db, platform, f.msg.adapterId, native, identity::Kind::User);
            f.msg.targetId = f.msg.senderId;
            f.msg.extra = {{"__identity_transport", platform}, {"__identity_native_sender", native},
                {"official_bot_id", "test"}, {"__identity_local_sender", "QQ-Official-test:" + native}};
        };
        setNative("requester");
        ASSERT_EQ(f.run(".bind qq 160703953"), "identity_email.queued");
        {
            std::unique_lock lock(adapter->mu);
            ASSERT_TRUE(adapter->cv.wait_for(lock, std::chrono::seconds(5), [&] { return adapter->replied; }));
            ASSERT_EQ(recipient, std::string("160703953@qq.com"));
        }
        setNative("other-user");
        ASSERT_EQ(f.run(".bind confirm " + deliveredCode), "identity_email.missing");
        setNative("requester");
        ASSERT_EQ(f.run(".bind confirm"), "identity_email.email_confirm_usage");
        ASSERT_EQ(f.run(".bind qq 160703954 " + deliveredCode), "identity_email.missing");
        ASSERT_EQ(f.run(".bind confirm " + deliveredCode), "identity_email.success");
        setNative("requester");
        ASSERT_EQ(f.msg.senderId, std::string("160703953"));
        ASSERT_EQ(f.run(".bind email 160703954"), "identity_email.conflict");
    }
}

TEST(PersonaPermission, QQOfficialOrdinaryMemberCannotSwitchButInviterCan) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    PersonaManager personas{f.db, f.i18n, f.cfg};
    f.router.setPersonaManager(&personas);
    const int pid = personas.createTemplate("官方群人格", "");
    ASSERT_TRUE(pid > 0);

    f.msg.platform = "qq_official";
    f.msg.adapterId = "official-test";
    f.msg.type = MessageType::kGroup;
    f.msg.targetId = "group-openid";
    f.msg.senderId = "normalized-user";
    f.msg.extra = {{"__identity_native_sender", "member-openid"}};

    ASSERT_EQ(f.run(".rpmode set 官方群人格"), f.i18n.tr(Locale::kZhHans, "persona.no_perm_admin"));
    ASSERT_FALSE(personas.hasGroupPersonaOverride(f.msg.targetId, f.msg.platform));

    setAccountGroupSetting(*f.db.getStorage(), f.msg.adapterId, f.msg.platform,
        f.msg.targetId, f.msg.targetId, "inviter", "member-openid");
    ASSERT_TRUE(f.run(".rpmode set 官方群人格").find("官方群人格") != std::string::npos);
    ASSERT_EQ(personas.getActivePersona(f.msg.targetId, f.msg.platform), pid);
}

TEST(PersonaPermission, PrivateSelectionIsPersonalAndNeverChangesGlobalPersona) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    PersonaManager personas{f.db, f.i18n, f.cfg};
    f.router.setPersonaManager(&personas);
    const int pid = personas.createTemplate("私聊人格", "");
    ASSERT_TRUE(pid > 0);

    f.msg.type = MessageType::kPrivate;
    f.msg.targetId = f.msg.senderId;
    f.msg.extra = json::object();

    ASSERT_TRUE(f.run(".rpmode set 私聊人格").find("私聊人格") != std::string::npos);
    ASSERT_EQ(f.cfg.get<int>("persona/global", 0), 0);
    ASSERT_TRUE(f.run(".rpmode").find("私聊人格") != std::string::npos);

    const auto defaultName = f.i18n.tr(Locale::kZhHans, "persona.default_name");
    ASSERT_EQ(f.run(".rpmode inherit"),
        f.i18n.tr(Locale::kZhHans, "persona.inherit", {{"name", defaultName}}));
    ASSERT_TRUE(f.run(".rpmode").find(defaultName) != std::string::npos);
    ASSERT_TRUE(f.run(".rpmode").find("私聊人格") == std::string::npos);
    ASSERT_EQ(f.cfg.get<int>("persona/global", 0), 0);
}

TEST(IdentityBind, BareCommandUsesCurrentHelpInEveryLocale) {
    LegacyFixture f;
    f.msg.extra["__identity_transport"] = "onebot_v11";
    ASSERT_TRUE(f.i18n.load());
    for (auto loc : {Locale::kZhHans, Locale::kZhHant, Locale::kEn, Locale::kJa}) {
        for (const auto* command : {".bind", ".bind help", ".bind qq", ".bind qqgroup", ".bind confirm"}) {
            f.msg.content = command;
            const auto reply = f.router.handleMessage(f.msg, loc);
            ASSERT_EQ(reply, f.i18n.tr(loc, "help.topic.bind"));
            ASSERT_TRUE(reply.find(".cloud auth") != std::string::npos);
            ASSERT_TRUE(reply.find(".bind qq <") != std::string::npos);
            ASSERT_TRUE(reply.find("安全绑定用法（在 OneBot") == std::string::npos);
        }
    }
}

TEST(IdentityBind, ExplicitEmailAndLegacyAliasesWorkWithAClientKeyWithoutOAuthIO) {
    for (bool legacy : {false, true}) {
        std::string code;
        std::atomic<int> cloudCalls{0};
        auto adapter = std::make_shared<BindingAdapter>();
        LegacyFixture f{[&](const json&, const std::string&, const std::string& body) {
            std::lock_guard lock(adapter->mu);
            std::istringstream input(body.substr(body.find(".bind confirm ")));
            std::string command, sub; input >> command >> sub >> code; return true;
        }, [&](const cloud_cards::Request&) { ++cloudCalls; return cloud_cards::Response{}; }};
        f.adapters.registerAdapter(adapter);
        f.cfg.set<json>("adapters", json::array({{{"id", f.msg.adapterId}, {"heart_api_key", "bdc_test_key"}}}));
        f.cfg.set<json>("identity_email", {{"enabled", true}, {"host", "smtp.example.com"}, {"port", 465}, {"ssl", true},
            {"user", "dice@example.com"}, {"pass", "test-only"}, {"from", "dice@example.com"}});
        f.msg.platform = "qq_official"; f.msg.type = MessageType::kPrivate;
        auto& bindings = identity::BindingStore::instance();
        f.msg.senderId = bindings.observeOfficial(f.db, "aliases", "native", identity::Kind::User);
        f.msg.extra = {{"__identity_transport", "qq_official"}, {"__identity_native_sender", "native"},
            {"official_bot_id", "aliases"}, {"__identity_local_sender", "QQ-Official-aliases:native"}};
        ASSERT_EQ(f.run(legacy ? ".bind email 160703953" : ".bind qq 160703953 email"), "identity_email.queued");
        {
            std::unique_lock lock(adapter->mu);
            ASSERT_TRUE(adapter->cv.wait_for(lock, std::chrono::seconds(5), [&] { return adapter->replied; }));
        }
        ASSERT_EQ(f.run(std::string(legacy ? ".bind email 160703953 " : ".bind qq 160703953 ") + code), "identity_email.success");
        ASSERT_EQ(cloudCalls.load(), 0);
    }
}

TEST(IdentityBind, MissingNativeIdentityDoesNotBind) {
    LegacyFixture f;
    f.msg.type = MessageType::kPrivate;
    f.msg.platform = "qq_official";
    f.msg.extra = {{"__identity_transport", "qq_official"},
        {"__identity_local_sender", "QQ-Official-test:missing"}};
    const auto before = f.db.getStorage()->get_all<IdentityEndpointRow>().size();
    const auto reply = f.run(".bind qq 160703953");
    ASSERT_EQ(reply, "identity_email.no_identity");
    ASSERT_EQ(f.db.getStorage()->get_all<IdentityEndpointRow>().size(), before);
}

TEST(IdentityBind, GroupCodesStayOutOfTranscriptsAndNeverBind) {
    LegacyFixture f;
    f.msg.platform = "qq_official";
    f.msg.extra["__identity_transport"] = "qq_official";
    ASSERT_EQ(f.run(".bind qq 160703953 12345678"), "identity_email.private_only");
    ASSERT_TRUE(f.router.isIdentityEmailCommand(f.msg));
    f.router.recordMessage(f.msg, "private only");
    ASSERT_TRUE(f.messages().empty());
    f.msg.content = ".bind email 160703953 12345678";
    ASSERT_TRUE(f.router.isIdentityEmailCommand(f.msg));
    ASSERT_EQ(f.run(".bind confirm 12345678"), "identity_email.private_only");
    ASSERT_TRUE(f.router.isIdentityEmailCommand(f.msg));
    f.router.recordMessage(f.msg, "private only");
    ASSERT_TRUE(f.messages().empty());
}

TEST(IdentityBind, ClientKeyPrefersOAuthWithoutSendingMail) {
    LegacyFixture f{{}, [](const cloud_cards::Request&) { return cloud_cards::Response{0, json::object()}; }};
    f.adapters.registerAdapter(std::make_shared<BindingAdapter>());
    f.cfg.set<json>("adapters", json::array({{{"id", f.msg.adapterId}, {"heart_api_key", "bdc_test_key"}}}));
    f.msg.type = MessageType::kPrivate; f.msg.platform = "qq_official";
    auto& bindings = identity::BindingStore::instance();
    f.msg.senderId = bindings.observeOfficial(f.db, "test", "native", identity::Kind::User);
    f.msg.extra = {{"__identity_transport", "qq_official"}, {"__identity_local_sender", "QQ-Official-test:native"},
        {"__identity_native_sender", "native"}, {"official_bot_id", "test"}};
    ASSERT_EQ(f.run(".bind qq 160703953"), "identity_email.oauth_queued");
    ASSERT_EQ(f.run(".bind confirm 12345678"), "identity_email.oauth_confirm_usage");
    ASSERT_EQ(f.run(".bind qq 160703953 email"), "identity_email.disabled");
    ASSERT_EQ(f.run(".bind email 160703953"), "identity_email.disabled");
}

TEST(IdentityBind, InfoDoesNotRecommendUnsafeDirectOfficialGroupBinding) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.msg.platform = "qq_official";
    f.msg.extra = {{"__identity_transport", "qq_official"}, {"official_bot_id", "test"},
        {"__identity_native_target", "group-openid"}, {"__identity_native_sender", "user-openid"}};
    auto groupInfo = f.run(".info qqgroup");
    ASSERT_TRUE(groupInfo.find(".bind qqgroup QQ-Official-test:group-openid") != std::string::npos);
    ASSERT_TRUE(groupInfo.find(".bind qqgroup <真实QQ号>") == std::string::npos);
    auto userInfo = f.run(".info qq");
    ASSERT_TRUE(userInfo.find(".bind confirm") != std::string::npos);
}

TEST(RollReply, LiteralBackslashesAndReasonsKeepCustomText) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "CUSTOM:{res}|{reason}", ContentFormat::kPlainText);
    ASSERT_EQ(f.run(".r 5-(-1)"), "CUSTOM:5-(-1)=6|");
    for (const auto* platform : {"onebot_v11", "qq_official"}) {
        f.msg.platform = platform;
        const auto reply = f.run(R"(.r 5-\(-1\))");
        ASSERT_TRUE(reply.rfind("CUSTOM:D100=", 0) == 0);
        ASSERT_TRUE(reply.ends_with(R"(|5-\(-1\))"));
        ASSERT_EQ(f.run(".r 1d1 测试"), "CUSTOM:1D1=1|测试");
    }
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result_reason", "SPECIAL:{reason}");
    ASSERT_EQ(f.run(".r 1d1 测试"), "SPECIAL:测试");
}

TEST(RollReply, PlainTextIsTheReasonForTheDefaultDie) {
    // DiceScript parses Chinese text as an unknown variable; Dice! treats it as a reason.
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "R:{res}|{reason}");
    for (const auto* order : {R"(["dicescript","dicenext","onedice"])", R"(["dicenext","onedice","dicescript"])"}) {
        f.cfg.set<std::string>("dice/expression_mode", "custom");
        f.cfg.set<json>("dice/expression_order", json::parse(order));
        // The default die keeps each engine's own detail format (D100=42 or 42).
        const auto reply = f.run(".r 他带着西服去干洗店");
        ASSERT_TRUE(reply.rfind("R:", 0) == 0);
        ASSERT_TRUE(reply.find("non") == std::string::npos);
        ASSERT_TRUE(reply.ends_with("|他带着西服去干洗店"));
        ASSERT_TRUE(f.run(".r 他带着 西服").ends_with("|他带着 西服"));
        const auto multi = f.run(".r 2#他带着西服");
        ASSERT_TRUE(multi.find("他带着西服") != std::string::npos);
        ASSERT_TRUE(multi.find(f.i18n.tr(Locale::kZhHans, "dice.error.non_numeric")) == std::string::npos);
        ASSERT_TRUE(f.run(".r 1d1 测试").ends_with("1|测试"));
    }
}

TEST(RollReply, DisabledReasonsShowOnlyTheResult) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "R:{res}|{reason}");
    f.cfg.set<bool>("dice/roll_reason_disabled", true);
    ASSERT_EQ(f.run(".r 1d1 攻击"), "R:1D1=1|");
    const auto text = f.run(".r 他带着西服去干洗店");
    ASSERT_TRUE(text.rfind("R:D100=", 0) == 0);
    ASSERT_TRUE(text.ends_with("|"));
    ASSERT_TRUE(f.run(".r 2#1d1 攻击").find("攻击") == std::string::npos);
    f.cfg.set<bool>("dice/roll_reason_disabled", false);
    ASSERT_EQ(f.run(".r 1d1 攻击"), "R:1D1=1|攻击");
}

TEST(RollReply, CustomEngineOrderControlsTheDetailFormat) {
    LegacyFixture f;
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "{res}");
    f.cfg.set<std::string>("dice/expression_mode", "custom");
    f.cfg.set<json>("dice/expression_order", json::array({"onedice", "dicenext"}));
    ASSERT_EQ(f.run(".r 2d1"), "2D1={1+1}(2)=2");
    f.cfg.set<json>("dice/expression_order", json::array({"dicenext", "onedice"}));
    ASSERT_EQ(f.run(".r 2d1"), "2D1=1+1=2");
}

TEST(SampleTemplate, RollReplyUsesChosenTextAndActualResult) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "{res} {sample:效果拔群|干得漂亮}");
    const auto reply = f.run(".r 1d1");
    ASSERT_TRUE(reply.find("1") != std::string::npos);
    ASSERT_TRUE(reply.find("效果拔群") != std::string::npos || reply.find("干得漂亮") != std::string::npos);
    ASSERT_TRUE(reply.find("sample:") == std::string::npos);
}

TEST(SampleTemplate, CustomReplyRetainsShorthandAndSelectedVariables) {
    LegacyFixture f;
    ASSERT_EQ(f.router.renderReply(f.msg, "{sample:{user}|{user}}", "", MatchType::kKeyword), "1000");
    ASSERT_EQ(f.router.renderReply(f.msg, "{甲|甲}", "", MatchType::kKeyword), "甲");
    ASSERT_EQ(f.router.renderReply(f.msg, "{sample:{roll:1d1}|{roll:1d1}}", "", MatchType::kKeyword), "1");
    ASSERT_EQ(f.router.renderReply(f.msg, "{sample:{$1}}", "^(.+)$", MatchType::kRegex), "");
    f.msg.content = "{sample:不执行|不执行}";
    ASSERT_EQ(f.router.renderReply(f.msg, "{sample:{$1}}", "^(.+)$", MatchType::kRegex), f.msg.content);
}

TEST(ReplyRegex, DispatchAndRenderedCapturesShareWholeMatchAndActualCondition) {
    LegacyFixture f;
    ReplyManager replies{f.db, f.cfg};
    auto rule = reply_definition::replyRuleFromJson({
        {"conditions", {{{"type", "keyword"}, {"content", "never"}},
                        {{"type", "regex"}, {"content", "(a)|(ab)"}}}},
        {"logic", "or"}, {"results", {"{$0}|{$1}|{$2}"}}
    });
    ASSERT_TRUE(replies.addRule(rule) > 0);
    const ReplyCtx ctx{f.msg.platform, f.msg.targetId, f.msg.senderId, f.msg.adapterId};
    f.msg.content = "ab";
    const auto picked = replies.pickReply(f.msg.content, ctx, false);
    ASSERT_TRUE(picked.rule.has_value());
    ASSERT_TRUE(picked.rule->matchType == MatchType::kRegex);
    ASSERT_EQ(f.router.renderReply(f.msg, replies.pickResult(*picked.rule),
        picked.rule->matchContent, picked.rule->matchType), "ab||ab");
    f.msg.content = "abc";
    ASSERT_FALSE(replies.pickReply(f.msg.content, ctx, false).rule.has_value());
    ASSERT_EQ(f.router.renderReply(f.msg, "{$0}|{$1}|{$2}", "(a)|(ab)", MatchType::kRegex), "||");
    f.msg.content = "aaaa";
    ASSERT_EQ(f.router.renderReply(f.msg, "{$0}|{$1}|{$2}", "(a+?)(a*)", MatchType::kRegex), "aaaa|a|aaa");
    f.msg.content = " a ";
    ASSERT_EQ(f.router.renderReply(f.msg, "{$0}|{$1}", "( a )", MatchType::kRegex), " a | a ");
}

TEST(ReplyRegex, CausalLiveAndDraftRenderTheSameCapturesWithoutReparsingUserText) {
    LegacyFixture f;
    CooldownManager cooldown;
    CounterStore counters{f.db};
    CausalRuleManager causal{f.db, f.cfg, cooldown, counters};
    auto rule = CausalRule::fromJSON({
        {"name", "regex capture"}, {"scope", "global"}, {"logic", "or"},
        {"conditions", {{{"type", "keyword"}, {"content", "never"}},
                        {{"type", "regex"}, {"content", "^点歌 (.+)$"}}}},
        {"actions", {{{"type", "reply"}, {"replies", {"已点播《{$1}》/{$0}"}}}}}
    });
    ASSERT_TRUE(causal.addRule(rule) > 0);
    f.msg.content = "点歌 测试";
    const auto render = [&](const CausalMatchResult& result) {
        return f.router.renderReplyWithGroups(f.msg, result.reply, result.captures);
    };
    const auto live = causal.matchAndExecute(f.msg.content, f.msg.senderId, f.msg.targetId, f.msg.senderName);
    const auto draft = causal.testDraft(rule, f.msg.content, f.msg.senderId, f.msg.targetId, f.msg.senderName);
    ASSERT_TRUE(live.matched);
    ASSERT_TRUE(draft.matched);
    ASSERT_EQ(render(live), "已点播《测试》/点歌 测试");
    ASSERT_EQ(render(live), render(draft));
    f.msg.content = "点歌 {sample:甲|乙}{roll:1d1}{$2}";
    const auto literal = causal.testDraft(rule, f.msg.content, "u", "g", "N");
    ASSERT_TRUE(literal.matched);
    ASSERT_EQ(render(literal), "已点播《{sample:甲|乙}{roll:1d1}{$2}》/" + f.msg.content);
    rule.conditions = {{CausalCondType::Prefix, "点歌 "}};
    const auto prefix = causal.testDraft(rule, f.msg.content, "u", "g", "N");
    ASSERT_TRUE(prefix.matched);
    ASSERT_EQ(render(prefix), render(literal));
}

TEST(LegacyReply, WeightedAnswersStripTheMarkerAfterDatabaseReload) {
    LegacyFixture f;
    ReplyManager replies{f.db, f.cfg};
    ReplyRule rule;
    rule.matchContent = "hello";
    rule.results = {"::5::你好"};
    ASSERT_TRUE(replies.addRule(rule) > 0);
    replies.loadRules();
    const auto matched = replies.matchMessage("hello");
    ASSERT_EQ(matched.size(), size_t(1));
    ASSERT_EQ(replies.pickResult(matched.front()), "你好");
}

TEST(LegacyReply, WeightTicketsAndInvalidMarkersMatchLegacyNumericSemantics) {
    const std::vector<std::string> answers = {"::2::甲", "乙", "::3::丙"};
    const std::vector<std::string> expected = {"甲", "甲", "乙", "丙", "丙", "丙"};
    for (uint64_t ticket = 0; ticket < expected.size(); ++ticket) {
        uint64_t totalSeen = 0;
        const auto result = weighted_reply::pick(answers, [&](uint64_t total) { totalSeen = total; return ticket; });
        ASSERT_EQ(totalSeen, uint64_t(6));
        ASSERT_EQ(result, expected[ticket]);
    }
    for (const auto* literal : {"::0::甲", "::-1::甲", "::abc::甲", "::2x::甲", "::1000000::甲", "::2甲"})
        ASSERT_EQ(weighted_reply::pick({literal}), literal);
    ASSERT_EQ(weighted_reply::pick({"::999999::甲"}), "甲");
    ASSERT_EQ(weighted_reply::pick({"前缀::2::甲"}), "甲");
    ASSERT_EQ(weighted_reply::pick({}), "");
}

TEST(LegacyReply, BareDeckReferencesWorkWithoutChangingVariablesOrUnknownText) {
    LegacyFixture f;
    std::ofstream(f.dir.path / "deck.json") << R"({"测试牌堆":["牌面"],"嵌套牌堆":["{测试牌堆}"],"user":["不应覆盖变量"]})";
    f.deck.loadDir(u8str(f.dir.path));
    ASSERT_EQ(f.deck.drawFromDeck("嵌套牌堆").value_or(""), "牌面");
    ASSERT_EQ(f.router.renderReply(f.msg, "{测试牌堆}/{%测试牌堆}/{嵌套牌堆}", "", MatchType::kKeyword, true), "牌面/牌面/牌面");
    ASSERT_EQ(f.router.renderReply(f.msg, "{测试牌堆}", "", MatchType::kKeyword), "{测试牌堆}");
    ASSERT_EQ(f.router.renderReply(f.msg, "{deck:测试牌堆}/{deck:%测试牌堆}/{deck:嵌套牌堆}", "", MatchType::kKeyword), "牌面/牌面/牌面");
    ASSERT_EQ(f.router.renderReply(f.msg, "{draw:测试牌堆}/{user}/{不存在的牌堆}", "", MatchType::kKeyword), "牌面/1000/{不存在的牌堆}");
    f.msg.content = "{测试牌堆}";
    ASSERT_EQ(f.router.renderReply(f.msg, "{$1}", "(.+)", MatchType::kRegex), "{测试牌堆}");
    ASSERT_EQ(f.router.renderReply(f.msg, "\\{测试牌堆}", "", MatchType::kKeyword), "\\{测试牌堆}");
}

TEST(LegacyReply, BareDeckReferencesShareDepletionOnlyWithinOneReply) {
    LegacyFixture f;
    std::ofstream(f.dir.path / "deck.json") << R"({"双牌":["甲","乙"],"单牌":["甲"]})";
    f.deck.loadDir(u8str(f.dir.path));
    for (int i = 0; i < 5; ++i) {
        const auto reply = f.router.renderReply(f.msg, "{双牌}{双牌}", "", MatchType::kKeyword, true);
        ASSERT_TRUE(reply == "甲乙" || reply == "乙甲");
        const auto explicitReply = f.router.renderReply(f.msg, "{deck:双牌}{deck:双牌}", "", MatchType::kKeyword);
        ASSERT_TRUE(explicitReply == "甲乙" || explicitReply == "乙甲");
    }
    ASSERT_EQ(f.router.renderReply(f.msg, "{%单牌}{%单牌}", "", MatchType::kKeyword, true), "甲甲");
    ASSERT_EQ(f.router.renderReply(f.msg, "{deck:%单牌}{deck:%单牌}", "", MatchType::kKeyword), "甲甲");
    ASSERT_EQ(f.router.renderReply(f.msg, "\\{deck:单牌}", "", MatchType::kKeyword), "\\{deck:单牌}");
}

TEST(LegacyReply, ImportedCompatibilityFlagPersistsAndNoticesCarryIt) {
    LegacyFixture f;
    ReplyManager replies{f.db, f.cfg};
    ReplyRule old;
    old.conditions = {{MatchType::kKeyword, "hello"}};
    old.results = {"::3::{旧牌堆}"}; old.legacyReferences = true;
    old.cooldownSec = 60; old.cooldownNotice = "{旧牌堆}";
    const auto id = replies.addRule(old);
    replies.loadRules();
    auto rules = replies.matchMessage("hello");
    ASSERT_EQ(rules.size(), size_t(1));
    ASSERT_TRUE(rules.front().legacyReferences);
    ASSERT_EQ(rules.front().resultWeights.front(), 3);
    ReplyCtx ctx{"onebot_v11", "123", "1000"};
    ASSERT_TRUE(replies.pickReply("hello", ctx).rule.has_value());
    const auto pick = replies.pickReply("hello", ctx);
    ASSERT_TRUE(pick.noticeLegacyReferences);
    ASSERT_EQ(pick.noticeRuleId, id);
}

TEST(LegacyReply, ExplicitHelpAndGlobalTextUseTheirOwnNamespaces) {
    LegacyFixture f;
    std::ofstream(f.dir.path / "deck.json") << R"({"同名":["牌面"]})";
    f.deck.loadDir(u8str(f.dir.path));
    f.i18n.setOverride(Locale::kZhHans, "help.topic.同名", "帮助内容");
    f.i18n.setOverride(Locale::kZhHans, "legacy.同名", "全局内容");
    f.i18n.setOverride(Locale::kZhHans, "dice.compat.check.single.critical", "优秀");
    ASSERT_EQ(f.router.renderReply(f.msg, "{text:strRollCriticalSuccess}", "", MatchType::kKeyword), "优秀");
    ASSERT_EQ(f.router.renderReply(f.msg, "{deck:同名}/{help:同名}/{text:同名}", "", MatchType::kKeyword), "牌面/帮助内容/全局内容");
    ASSERT_EQ(f.router.renderReply(f.msg, "{help:缺失}/{text:缺失}/{deck:缺失}", "", MatchType::kKeyword), "{help:缺失}/{text:缺失}/{deck:缺失}");
    ASSERT_EQ(f.router.renderReply(f.msg, "\\{help:同名}/\\{text:同名}", "", MatchType::kKeyword), "\\{help:同名}/\\{text:同名}");
}

TEST(LegacyHelp, SelectedModHelpUsesContextWithoutChangingExistingPrioritiesOrScope) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load()); // Exercise real builtin help, not missing-resource placeholder keys.
    int calls=0;
    f.router.setHelpProvider([] { return std::vector<std::pair<std::string,std::string>>{{"shared","JS help"}}; });
    f.router.setLegacyModHelpProvider([] { return std::vector<std::pair<std::string,std::string>>{
        {"mod-example","raw:{nick}"},{"shared","must-not-win"},{"r","must-not-win"},{"unselected","untouched"}
    }; }, [&](const std::string& topic,const Message& message) {
        ++calls;
        if(topic!="mod-example") throw std::runtime_error("rendered unselected help");
        return "mod:"+message.senderName+":"+message.senderId;
    });
    const auto catalog=f.router.allHelp(Locale::kZhHans);
    ASSERT_EQ(calls,0);
    ASSERT_EQ(f.run(".help MOD-EXAMPLE"),std::string("mod:玩家:1000"));
    ASSERT_EQ(calls,1);
    ASSERT_EQ(f.run(".help shared"),std::string("JS help"));
    ASSERT_TRUE(f.run(".help r").find("must-not-win")==std::string::npos);
    ASSERT_EQ(calls,1);
    ASSERT_EQ(f.router.renderReply(f.msg,"{help:MOD-EXAMPLE}","",MatchType::kKeyword),std::string("mod:玩家:1000"));
    ASSERT_EQ(f.router.renderReply(f.msg,"{mod-example}","",MatchType::kKeyword,true),std::string("mod:玩家:1000"));
    ASSERT_EQ(calls,3);
    f.setting("helpScope","not-the-plugin-source");
    ASSERT_TRUE(f.run(".help mod-example").find("mod:玩家:1000")==std::string::npos);
    ASSERT_EQ(calls,3);
}

TEST(ReplyWeights, FormalWeightsPersistZeroAndDoNotParseLiteralMarkers) {
    LegacyFixture f;
    ReplyManager replies{f.db, f.cfg};
    auto rule = reply_definition::replyRuleFromJson({{"matchContent", "hello"},
        {"results", {"不抽取", "::5::原文"}}, {"resultWeights", {0, 3}}});
    ASSERT_EQ(reply_definition::replyRuleValidate(rule), "");
    const auto id = replies.addRule(rule);
    ASSERT_TRUE(id > 0);
    replies.loadRules();
    const auto loaded = replies.matchMessage("hello");
    ASSERT_EQ(loaded.size(), size_t(1));
    ASSERT_EQ(loaded.front().resultWeights[0], 0);
    ASSERT_EQ(loaded.front().resultWeights[1], 3);
    ASSERT_EQ(replies.pickResult(loaded.front()), "::5::原文");
    auto row = f.db.getStorage()->get<ReplyRuleRow>(id);
    ASSERT_TRUE(json::parse(row.results).front().is_object());
}

TEST(ReplyWeights, InvalidWeightsAndEmptyAnswersAreRejected) {
    auto rule = reply_definition::replyRuleFromJson({{"matchContent", "hello"}, {"results", {"甲", "乙"}}, {"resultWeights", {3, 1}}});
    ASSERT_EQ(reply_definition::replyRuleValidate(rule), "");
    rule.resultWeights = {0, 0};
    ASSERT_FALSE(reply_definition::replyRuleValidate(rule).empty());
    rule.resultWeights = {1};
    ASSERT_FALSE(reply_definition::replyRuleValidate(rule).empty());
    rule.resultWeights = {-1, 1};
    ASSERT_FALSE(reply_definition::replyRuleValidate(rule).empty());
    rule.resultWeights = {1000000, 1};
    ASSERT_FALSE(reply_definition::replyRuleValidate(rule).empty());
    rule.results = {"", "乙"}; rule.resultWeights = {1, 1};
    ASSERT_FALSE(reply_definition::replyRuleValidate(rule).empty());
    bool rejected = false;
    try { reply_definition::replyRuleFromJson({{"results", {"甲"}}, {"resultWeights", {1.5}}}); }
    catch (const std::exception&) { rejected = true; }
    ASSERT_TRUE(rejected);
    rule = reply_definition::replyRuleFromJson({{"matchContent", "hello"}, {"results", {""}}});
    ASSERT_FALSE(reply_definition::replyRuleValidate(rule).empty());
}

TEST(PokeReply, UsesAdvancedLimitsWithoutTextMatchingAndSeparatesAccounts) {
    LegacyFixture f;
    ReplyManager replies{f.db, f.cfg};
    auto rule = reply_definition::replyRuleFromJson({{"results", {"甲", "乙"}}, {"resultWeights", {0, 1}},
        {"cooldownSec", 30}, {"cooldownNotice", "冷却"}, {"dayLimit", 1}});
    ASSERT_EQ(reply_definition::replyRuleValidate(rule, true), "");
    ASSERT_FALSE(reply_definition::replyRuleValidate(rule).empty());
    const ReplyCtx ctx{f.msg.platform, f.msg.targetId, f.msg.senderId};
    auto first = replies.pickEventReply(rule, ctx, "poke|account-1|");
    ASSERT_TRUE(first.rule.has_value());
    ASSERT_EQ(replies.pickResult(*first.rule), "乙");
    ASSERT_EQ(replies.pickEventReply(rule, ctx, "poke|account-1|").notice, "冷却");
    ASSERT_TRUE(replies.pickEventReply(rule, ctx, "poke|account-2|").rule.has_value());
    ASSERT_TRUE(replies.matchMessage("戳一戳").empty());
    rule.enabled = false;
    ASSERT_FALSE(replies.pickEventReply(rule, ctx, "disabled|").rule.has_value());
    rule.enabled = true; rule.prob = 0;
    ASSERT_FALSE(replies.pickEventReply(rule, ctx, "prob-zero|").rule.has_value());
    rule.prob = 100; rule.scopeMode = "allow"; rule.scopeIds = "9999";
    ASSERT_FALSE(replies.pickEventReply(rule, ctx, "outside|").rule.has_value());
}

TEST(PokeReply, CloserLegacyConfigurationStillOverridesInheritedNewReply) {
    json all = {{"events", {{"poke_reply", {{"results", {"全局"}}, {"resultWeights", {1}}}}}}};
    all["dice"]["scoped_overrides"]["account"]["1"]["events"] = {{"poke", "旧账号"}, {"poke_command", ".jrrp"}};
    all["dice"]["scoped_overrides"]["account"]["2"]["events"] = {{"poke_enabled", false}};
    auto ev = poke_reply::resolveEvents(all, "onebot_v11", "1");
    ASSERT_FALSE(ev.contains("poke_reply"));
    auto definition = poke_reply::definition(ev, "默认");
    ASSERT_EQ(definition["results"][0].get<std::string>(), "旧账号");
    ASSERT_EQ(definition["command"].get<std::string>(), ".jrrp");
    ev = poke_reply::resolveEvents(all, "onebot_v11", "2");
    ASSERT_TRUE(ev.contains("poke_reply"));
    ASSERT_FALSE(poke_reply::definition(ev, "默认")["enabled"].get<bool>());
}

TEST(SampleTemplate, TextCommandSupportsNestedChoicesAndDice) {
    LegacyFixture f;
    ASSERT_EQ(f.run(".text {sample:{sample:{user}}}"), "1000");
    ASSERT_EQ(f.run(".text {sample:{1d1}|{1d1}}"), "1");
}

TEST(BotText, PersistsPerAccountAndConversationAndShowsUsageWithoutChangingState) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    ASSERT_TRUE(f.run(".bot text").find(".bot text plain") != std::string::npos);
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));
    f.run("。bot text plain");
    ASSERT_TRUE(f.router.conversationPlainText(f.msg));
    f.run(".bot text invalid");
    ASSERT_TRUE(f.router.conversationPlainText(f.msg));
    f.run(".bot text rich 9999"); // Another bot's setting must stay untouched.
    ASSERT_TRUE(f.router.conversationPlainText(f.msg));
    auto other = f.msg;
    other.adapterId = "other-bot";
    ASSERT_FALSE(f.router.conversationPlainText(other));
    other = f.msg; other.targetId = "other-group";
    ASSERT_FALSE(f.router.conversationPlainText(other));
    other = f.msg; other.type = MessageType::kPrivate;
    ASSERT_FALSE(f.router.conversationPlainText(other));
    f.msg.type = MessageType::kPrivate;
    f.run(".bot text plain");
    ASSERT_TRUE(f.router.conversationPlainText(f.msg));
    f.run(".bot text rich");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));
    f.msg.type = MessageType::kGroup;
    ASSERT_TRUE(f.router.conversationPlainText(f.msg));
    CommandRouter reloaded(f.db, f.cfg, f.engine, f.i18n, f.resolver, f.cards, f.deck, f.adapters);
    ASSERT_TRUE(reloaded.conversationPlainText(f.msg));
    f.run(".bot off");
    f.run(".bot text rich");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));
    ASSERT_TRUE(f.router.isGroupDisabled(f.msg));
}

TEST(BotText, PermissionChecksIncludeOfficialGroupsWithoutTrustedRoles) {
    LegacyFixture f;
    f.msg.extra = {{"role", "member"}};
    f.run(".bot text plain");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));
    f.msg.platform = "qq_official";
    f.run(".bot text plain");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));
    f.master();
    f.msg.extra["__identity_native_sender"] = f.msg.senderId;
    f.run(".bot text plain");
    ASSERT_TRUE(f.router.conversationPlainText(f.msg));
}

TEST(BotText, CustomMarkdownTemplateDowngradesBeforeDiceValuesAreInserted) {
    LegacyFixture f;
    f.i18n.load();
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "**{nick}**：`{res}`", ContentFormat::kMarkdown);
    f.run(".bot text plain");
    I18n::beginOutboundCapture(f.router.conversationPlainText(f.msg)
        ? ContentFormat::kPlainText : ContentFormat::kMarkdown);
    const auto reply = f.run(".r 1d1");
    const auto format = I18n::endOutboundCapture();
    ASSERT_TRUE(reply.find("**") == std::string::npos);
    ASSERT_TRUE(reply.find('`') == std::string::npos);
    ASSERT_EQ(static_cast<int>(format), static_cast<int>(ContentFormat::kPlainText));
    f.run(".bot text rich");
    I18n::beginOutboundCapture(ContentFormat::kMarkdown);
    ASSERT_TRUE(f.run(".r 1d1").find("**") != std::string::npos);
    ASSERT_EQ(static_cast<int>(I18n::endOutboundCapture()), static_cast<int>(ContentFormat::kMarkdown));
}

TEST(BotText, OfficialInviterUsesNativeIdentityAndOnlyControlsTheInvitedBotAndGroup) {
    LegacyFixture f;
    f.msg.platform = "qq_official";
    f.msg.extra = {{"__identity_native_sender", "inviter-openid"}};
    f.setting("inviter", "inviter-openid");
    f.run(".bot text plain");
    ASSERT_TRUE(f.router.conversationPlainText(f.msg));
    f.run(".bot text rich");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));

    f.msg.extra["__identity_native_sender"] = "another-openid";
    f.run(".bot text plain");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));
    f.msg.senderId = "inviter-openid"; // A public ID must not substitute for the native identity.
    f.run(".bot text plain");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));
    f.msg.extra.erase("__identity_native_sender");
    f.run(".bot text plain");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));

    f.msg.extra["__identity_native_sender"] = "inviter-openid";
    f.msg.adapterId = "another-bot";
    f.run(".bot text plain");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));
    f.msg.adapterId = "log-test";
    f.msg.targetId = "another-group";
    f.run(".bot text plain");
    ASSERT_FALSE(f.router.conversationPlainText(f.msg));
}


TEST(GroupManagement, LastCommandTimeIsPreciseAndAccountScoped) {
    LegacyFixture f;
    f.router.setGroupSettingFor(f.msg.platform, f.msg.targetId, "lastCommandAt",
        "2026-01-01T00:00:00.000Z", "other-account", "other-native-id");
    f.router.markGroupActive(f.msg.platform, f.msg.targetId, f.msg.adapterId, "native-group");
    const auto at = f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "lastCommandAt", f.msg.adapterId);
    ASSERT_EQ(at.size(), size_t(24));
    ASSERT_EQ(at.back(), 'Z');
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "lastCommandAt"), at);
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "lastCommandAt", "other-account"),
        "2026-01-01T00:00:00.000Z");
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "lastActiveAt", f.msg.adapterId).size(), size_t(10));
    const auto rows = f.db.getStorage()->get_all<GroupAccountSettingRow>(sqlite_orm::where(
        sqlite_orm::c(&GroupAccountSettingRow::adapterId) == f.msg.adapterId and
        sqlite_orm::c(&GroupAccountSettingRow::key) == std::string("lastCommandAt")));
    ASSERT_EQ(rows.size(), size_t(1));
    ASSERT_EQ(rows.front().endpointId, "native-group");
    f.db.close();
    ASSERT_TRUE(f.db.open(u8str(f.dir.path / "test.db")));
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "lastCommandAt", f.msg.adapterId), at);
}

TEST(LegacyCommands, GrowthParsesCompactValuesAndWritesTheCorrectSign) {
    LegacyFixture f;
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "侦查", 60);
    ASSERT_EQ(f.run(".en侦查0-1/1"), "card.en.success");
    ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "侦查").value_or(-999), 1);
    ASSERT_EQ(f.run(".en 侦查 0 +1/-1"), "card.en.success");
    ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "侦查").value_or(-999), -1);
    ASSERT_EQ(f.run(".en侦查0+2"), "card.en.success");
    ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "侦查").value_or(-999), 2);
    ASSERT_EQ(f.run(".en侦查0+2d1k1"), "card.en.success");
    ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "侦查").value_or(-999), 1);
}

TEST(LegacyCommands, SlashDefaultPrefixPreservesExplicitCustomPrefixes) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    ASSERT_FALSE(f.run("/r1d1").empty());
    ASSERT_EQ(f.run("/help /r"), f.run(".help .r"));
    f.msg.platform = "qq_official";
    ASSERT_FALSE(f.run("/r1d1").empty());
    f.cfg.set<json>("dice/command_prefixes", json::array({"!"}));
    ASSERT_TRUE(f.run("/r1d1").empty());
    ASSERT_FALSE(f.run("!r1d1").empty());
}

TEST(SecureRandom, BothProvidersWorkThroughAllExpressionEnginesAndReload) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.cfg.set<std::string>("dice/expression_mode", "custom");
    ASSERT_TRUE(f.cfg.save()); // Initialize the complete configuration before testing section-only updates.
    for (const auto* source : {"openssl", "system"}) {
        ASSERT_TRUE(f.cfg.setAndSave("dice/random_source", source));
        ConfigManager persisted{u8str(f.dir.path / "config")};
        ASSERT_TRUE(persisted.load());
        ASSERT_EQ(persisted.get<std::string>("dice/random_source", ""), std::string(source));
        f.cfg.emitConfigChanged();
        ASSERT_TRUE(secure_random::source() == secure_random::parseSource(source));
        for (const auto* engine : {"dicenext", "onedice", "dicescript"}) {
            f.cfg.set<json>("dice/expression_order", json::array({engine}));
            const auto reply = f.run(".r 4d6");
            ASSERT_FALSE(reply.empty());
            ASSERT_TRUE(reply.find("错误") == std::string::npos);
            ASSERT_TRUE(reply.find("4d6") != std::string::npos || reply.find("4D6") != std::string::npos);
        }
    }
}

TEST(QQCharacterStatus, UsesStoredValuesAndActualAttributeChanges) {
    LegacyFixture f;
    f.msg.platform = "qq_official";
    f.cfg.set<bool>("dice/auto_card", false);
    f.run(".pc new 调查员");
    f.run(".st hp14/14 san65/99 mp12/12");
    auto reply = f.run(".st hp-2");
    auto card = f.router.lastOfficialCard();
    ASSERT_TRUE(card != nullptr);
    ASSERT_EQ(card->original, reply);
    ASSERT_EQ(card->vitals[0].current, 12);
    ASSERT_EQ(card->vitals[0].maximum.value_or(-1), 14);
    ASSERT_EQ(card->changes[0].before.value_or(-1), 14);
    ASSERT_EQ(card->changes[0].after, 12);
    const auto before = f.cards.getAttrs(f.msg.senderId, f.msg.targetId);
    reply = f.run(".pc status");
    ASSERT_TRUE(reply.find("12/14") != std::string::npos);
    ASSERT_TRUE(f.cards.getAttrs(f.msg.senderId, f.msg.targetId) == before);
    ASSERT_TRUE(f.router.lastOfficialCard()->statusOnly);
    f.run(".pc nonsense");
    ASSERT_TRUE(f.router.lastOfficialCard() == nullptr);
    f.msg.platform = "onebot_v11";
    ASSERT_TRUE(f.run(".pc status").find("12/14") != std::string::npos);
    ASSERT_TRUE(f.router.lastOfficialCard() == nullptr);
}

TEST(QQCharacterStatus, ShortcutsFollowConfiguredPrefixAndNeverIncludeUserText) {
    LegacyFixture f;
    f.msg.platform = "qq_official";
    f.cfg.set<bool>("dice/auto_card", false);
    f.run(".st hp10/10");
    f.cfg.set<json>("dice/command_prefixes", json::array({"!"}));
    f.run("!pc status");
    auto card = f.router.lastOfficialCard();
    ASSERT_TRUE(card != nullptr);
    ASSERT_EQ(card->commands[0].text, "!pc status");
    ASSERT_EQ(card->commands[2].text, "!st ");
    f.msg.atList = {"other-user"};
    ASSERT_EQ(f.run("!pc status"), "qq_rich.status_usage");
    ASSERT_TRUE(f.router.lastOfficialCard() == nullptr);
}

TEST(QQCharacterStatus, CompactionPreservesCustomRepliesAndOtherPlatforms) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.cfg.set<bool>("dice/auto_card", false);
    for (const auto* platform : {"qq_official", "onebot_v11", "milky", "discord", "kook"}) {
        f.msg.platform = platform;
        f.run(".st hp14/14");
        const auto reply = f.run(".st hp-2");
        ASSERT_EQ(reply, f.i18n.tr(Locale::kZhHans, "card.st.done", {{"nick", "<玩家>"}, {"detail", "生命值:14/14 → 12/14"}}));
        auto card = f.router.lastOfficialCard();
        if (f.msg.platform == "qq_official") {
            ASSERT_TRUE(card != nullptr);
            ASSERT_TRUE(card->body.has_value());
            ASSERT_TRUE(card->body->empty());
            ASSERT_EQ(card->original, reply);
        } else ASSERT_TRUE(card == nullptr);
    }
    f.msg.platform = "qq_official";
    f.i18n.setOverride(Locale::kZhHans, "card.st.done", "自定义回执：{detail}；请记入跑团笔记");
    const auto custom = f.run(".st hp+1");
    ASSERT_FALSE(f.router.lastOfficialCard()->body.has_value());
    ASSERT_TRUE(qq_rich::render(*f.router.lastOfficialCard(), true, false).find("请记入跑团笔记") != std::string::npos);
    ASSERT_EQ(f.router.lastOfficialCard()->original, custom);
}

TEST(LegacyCommands, OfficialQQPinsSnCardAboveLaterReplies) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.msg.platform = "qq_official";
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "hp", 14);
    const auto set = f.run(".sn");
    const auto banner = f.router.officialSnBanner(f.msg);
    ASSERT_FALSE(banner.empty());
    ASSERT_TRUE(set.find(banner) != std::string::npos);
    ASSERT_TRUE(banner.find("hp14") != std::string::npos);
    f.run("/sn off");
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    f.run("/sn");
    ASSERT_EQ(f.router.officialSnBanner(f.msg), banner);
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "hp", 12);
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).find("hp12") != std::string::npos);
    const auto longCard = f.run(".sn {nick}" + std::string(200, 'a'));
    const auto truncated = f.router.officialSnBanner(f.msg);
    ASSERT_TRUE(truncated.find("…") != std::string::npos);
    ASSERT_TRUE(truncated.size() < longCard.size());
    ASSERT_EQ(f.run(".sn off"), f.i18n.tr(Locale::kZhHans, "sn.cleared"));
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    f.msg.platform = "onebot_v11";
    ASSERT_TRUE(f.run(".sn").find("hp12") != std::string::npos);
    f.msg.platform = "qq_official";
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
}

TEST(LegacyCommands, SnRendersThePlayersSelectedAttributesOnBothPlatforms) {
    for (const char* platform : {"qq_official", "onebot_v11"}) {
        LegacyFixture f;
        ASSERT_TRUE(f.i18n.load());
        f.msg.platform = platform;
        const auto blank = f.run(".sn hp sp san");
        ASSERT_TRUE(blank.find("玩家") != std::string::npos);
        ASSERT_TRUE(blank.find("99/99") == std::string::npos);
        ASSERT_TRUE(f.router.lastReplyIsSnAcknowledgment());
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "hp", 9);
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "sp", 1);
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "mp", 0);
        f.cards.setAttr(f.msg.senderId, f.msg.targetId, "san", 50);
        auto first = f.run(".sn");
        ASSERT_TRUE(first.find("sp1") != std::string::npos);
        ASSERT_TRUE(first.find("mp0") == std::string::npos);
        auto second = f.run(".sn mp hp san");
        ASSERT_TRUE(second.find("mp0") < second.find("hp9"));
        ASSERT_TRUE(second.find("san50") != std::string::npos);
        ASSERT_TRUE(second.find("sp1") == std::string::npos);
        ASSERT_EQ(second, f.run(".sn"));
        f.run(".r 1d1");
        ASSERT_FALSE(f.router.lastReplyIsSnAcknowledgment());
        if (f.msg.platform == "qq_official") {
            auto banner = f.router.officialSnBanner(f.msg);
            ASSERT_FALSE(banner.empty());
            ASSERT_TRUE(second.find(banner) != std::string::npos);
        }
        f.run(".sn {nick}:{hp}");
        ASSERT_TRUE(f.run(".sn").find("玩家:9") != std::string::npos);
        f.run(".sn off");
        ASSERT_TRUE(f.run(".sn").find("mp0") == std::string::npos);
    }
}

namespace {
class SnCardAdapter final : public BindingAdapter {
public:
    std::string card;
    int updates = 0;
    std::string platform() const override { return "onebot_v11"; }
    void setGroupCard(const std::string&, const std::string&, const std::string& value) override { card = value; ++updates; }
};
}

TEST(LegacyCommands, SnDoesNotAppendAnEchoedOneBotCardToItself) {
    LegacyFixture f;
    auto adapter = std::make_shared<SnCardAdapter>();
    f.adapters.registerAdapter(adapter);
    f.msg.extra["card"] = "笑嘻嘻";
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "san", 99);
    f.run(".sn san");
    ASSERT_TRUE(adapter->card.find("笑嘻嘻 san99") == 0);
    f.msg.extra["card"] = adapter->card;
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "hp", 9);
    f.run(".sn hp");
    ASSERT_TRUE(adapter->card.find("笑嘻嘻 hp9") == 0);
    ASSERT_TRUE(adapter->card.find("san") == std::string::npos);
    f.msg.extra["card"] = "新名";
    f.run(".sn");
    ASSERT_TRUE(adapter->card.find("新名 hp9") == 0);
}

TEST(LegacyCommands, SnAutoIncludesStoredDndSkills) {
    LegacyFixture f;
    auto adapter = std::make_shared<SnCardAdapter>();
    f.adapters.registerAdapter(adapter);
    ASSERT_EQ(f.run(".setdnd on"), "setdnd.on");
    f.run(".pc new 游侠");
    f.run(".st 运动3 察觉0");
    ASSERT_FALSE(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "运动").has_value());

    f.run(".sn 运动 察觉 隐匿");
    f.run(".sn auto");
    ASSERT_EQ(adapter->card, "游侠 运动3 察觉0");
    f.msg.extra["card"] = adapter->card;
    f.run(".st 运动+2");
    ASSERT_EQ(adapter->card, "游侠 运动5 察觉0");

    f.msg.extra["card"] = adapter->card;
    f.run(".sn {nick} 运动{运动}");
    ASSERT_EQ(adapter->card, "玩家 运动5");
    f.msg.extra["card"] = adapter->card;
    f.run(".st 运动+1");
    ASSERT_EQ(adapter->card, "玩家 运动6");

    f.msg.platform = "qq_official";
    f.msg.extra.erase("card");
    f.run(".setdnd on");
    f.run(".sn 运动 察觉");
    ASSERT_EQ(f.router.officialSnBanner(f.msg), "游侠 运动6 察觉0");
    ASSERT_EQ(adapter->card, "玩家 运动6");
}

TEST(LegacyCommands, SnAutoDefaultIsLivePersistentAndRespectsPersonalChoices) {
    LegacyFixture f;
    auto adapter = std::make_shared<SnCardAdapter>();
    f.adapters.registerAdapter(adapter);
    f.cfg.set<bool>("dice/auto_card", false);
    f.run(".st hp10/20");
    ASSERT_EQ(adapter->updates, 0);
    f.cfg.set<bool>("dice/sn_auto", true);
    ASSERT_TRUE(f.cfg.save());
    ASSERT_TRUE(f.cfg.load());
    f.run(".st hp+1");
    ASSERT_EQ(adapter->card, "玩家 hp11/20");
    f.run(".sn auto off");
    const int stopped = adapter->updates;
    f.run(".st hp+1");
    ASSERT_EQ(adapter->updates, stopped);
    f.cfg.set<bool>("dice/sn_auto", false);
    f.cfg.set<bool>("dice/sn_auto", true);
    f.run(".st hp+1");
    ASSERT_EQ(adapter->updates, stopped);

    f.run(".sn auto on");
    f.cfg.set<bool>("dice/sn_auto", false);
    f.run(".st hp+1");
    ASSERT_EQ(adapter->card, "玩家 hp14/20");
    f.run(".sn off");
    f.cfg.set<bool>("dice/sn_auto", true);
    const int cleared = adapter->updates;
    f.run(".st hp+1");
    ASSERT_EQ(adapter->updates, cleared);
    ASSERT_TRUE(adapter->card.empty());
}

TEST(LegacyCommands, SnAutoDefaultPreservesLegacyOptOutAndGroupIsolation) {
    LegacyFixture f;
    auto adapter = std::make_shared<SnCardAdapter>();
    f.adapters.registerAdapter(adapter);
    f.cfg.set<bool>("dice/auto_card", false);
    f.cfg.set<bool>("dice/sn_auto", true);
    UserSettingRow old;
    old.userId = f.msg.senderId; old.groupId = f.msg.targetId; old.key = "snAuto"; old.value = "";
    f.db.getStorage()->insert(old);
    f.run(".st hp10");
    ASSERT_EQ(adapter->updates, 0);
    f.msg.targetId = "other-group";
    f.run(".st hp9");
    ASSERT_EQ(adapter->updates, 1);
    f.msg.targetId = "2000";
    f.msg.senderId = "other-player";
    f.run(".st hp8");
    ASSERT_EQ(adapter->updates, 2);
    f.msg.type = MessageType::kPrivate;
    f.run(".st hp7");
    ASSERT_EQ(adapter->updates, 2);
}

TEST(LegacyCommands, SnAutoDefaultSkipsMissingAttributesAndUsesSelectedContent) {
    LegacyFixture f;
    auto adapter = std::make_shared<SnCardAdapter>();
    f.adapters.registerAdapter(adapter);
    f.cfg.set<bool>("dice/auto_card", false);
    f.cfg.set<bool>("dice/sn_auto", true);
    f.run(".pc new 调查员");
    f.run(".st 力量50");
    ASSERT_EQ(adapter->updates, 0);
    f.run(".setsn mp");
    f.run(".st mp0");
    ASSERT_EQ(adapter->card, "调查员 mp0/0");
    f.run(".sn dex");
    const int missing = adapter->updates;
    f.run(".st mp1");
    ASSERT_EQ(adapter->updates, missing);
    f.run(".st dex60");
    ASSERT_EQ(adapter->card, "调查员 dex60");
    f.run(".sn {nick} MP{mp}");
    f.run(".st mp+1");
    ASSERT_EQ(adapter->card, "玩家 MP2");
    f.run(".sn {nick} 缺失{unknown}");
    const int missingTemplate = adapter->updates;
    f.run(".st mp+1");
    ASSERT_EQ(adapter->updates, missingTemplate);
    f.cfg.set<bool>("dice/sn_auto", false);
    f.run(".sn mp");
    const int defaultOff = adapter->updates;
    f.run(".st mp+1");
    ASSERT_EQ(adapter->updates, defaultOff);
}

TEST(LegacyCommands, OfficialSnAutoDefaultUsesBannerWithoutChangingRealCards) {
    LegacyFixture f;
    auto adapter = std::make_shared<SnCardAdapter>();
    f.adapters.registerAdapter(adapter);
    f.msg.platform = "qq_official";
    f.cfg.set<bool>("dice/auto_card", false);
    f.cfg.set<bool>("dice/sn_auto", true);
    f.run(".st 力量50");
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    f.run(".st san0");
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).find("san0") != std::string::npos);
    ASSERT_EQ(adapter->updates, 0);
    f.cfg.set<bool>("dice/sn_auto", false);
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    f.cfg.set<bool>("dice/sn_auto", true);
    f.cfg.set<std::string>("dice/qq_sn_banner", "off");
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    f.cfg.set<std::string>("dice/qq_sn_banner", "plain");
    f.run(".sn auto off");
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    f.run(".sn");
    ASSERT_FALSE(f.router.officialSnBanner(f.msg).empty());
    f.run(".sn off");
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    f.msg.type = MessageType::kPrivate;
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
}

TEST(LegacyCommands, OfficialSnRespectsScopedSettingsAndRetainsPlayerOptIn) {
    LegacyFixture f;
    f.msg.platform = "qq_official";
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    ASSERT_EQ(f.router.officialSnBannerStyle(f.msg), "small_red");
    ASSERT_EQ(f.router.officialSnBannerColor(f.msg), "#E5484D");
    scoped_settings::setSection(f.cfg, "adapter", "qq_official", "dice", {{"qq_sn_color", "#22c55e"}});
    ASSERT_EQ(f.router.officialSnBannerColor(f.msg), "#22C55E");
    scoped_settings::setSection(f.cfg, "adapter", "qq_official", "dice", {{"qq_sn_color", "}\\evil"}});
    ASSERT_EQ(f.router.officialSnBannerColor(f.msg), "#E5484D");
    scoped_settings::setSection(f.cfg, "adapter", "qq_official", "dice", json::object(), json::array({"qq_sn_color"}));
    f.run(".sn");
    const auto card = f.router.officialSnBanner(f.msg);
    ASSERT_FALSE(card.empty());
    f.cfg.set<std::string>("dice/qq_sn_banner", "off");
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    ASSERT_EQ(f.run(".sn"), "sn.saved_official_hidden");
    ASSERT_EQ(f.run(".sn auto"), "sn.saved_official_hidden");
    scoped_settings::setSection(f.cfg, "adapter", "qq_official", "dice", {{"qq_sn_banner", "quote"}});
    ASSERT_EQ(f.router.officialSnBannerStyle(f.msg), "quote");
    ASSERT_EQ(f.router.officialSnBanner(f.msg), card);
    scoped_settings::setSection(f.cfg, "account", f.msg.adapterId, "dice",
        {{"qq_sn_banner", "custom"}, {"qq_sn_template", "**{sn}**"}});
    ASSERT_EQ(f.router.officialSnBannerStyle(f.msg), "custom");
    ASSERT_EQ(f.router.officialSnBannerTemplate(f.msg), "**{sn}**");
    ASSERT_TRUE(f.cfg.save());
    ASSERT_TRUE(f.cfg.load());
    ASSERT_EQ(f.router.officialSnBannerTemplate(f.msg), "**{sn}**");
    scoped_settings::setSection(f.cfg, "account", f.msg.adapterId, "dice", json::object(),
        json::array({"qq_sn_banner", "qq_sn_template"}));
    ASSERT_EQ(f.router.officialSnBannerStyle(f.msg), "quote");
    ASSERT_EQ(f.router.officialSnBannerTemplate(f.msg), "> {sn}");
    f.msg.type = MessageType::kChannel;
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    f.msg.type = MessageType::kGroup;
    f.run(".sn off");
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
    f.cfg.set<std::string>("dice/qq_sn_banner", "plain");
    ASSERT_TRUE(f.router.officialSnBanner(f.msg).empty());
}

TEST(LegacyCommands, InvalidGrowthNeverWritesTheCard) {
    LegacyFixture f;
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "侦查", 60);
    ASSERT_EQ(f.run(".en侦查0+invalid"), "dice.error.roll");
    ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "侦查").value_or(-999), 60);
    ASSERT_EQ(f.run(".en侦查1000+1"), "card.en.usage");
    ASSERT_EQ(f.run(".en侦查0+1/"), "card.en.usage");
    ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "侦查").value_or(-999), 60);
}

TEST(LegacyCommands, InitiativeUsesTheExpressionForEveryEntry) {
    LegacyFixture f;
    ASSERT_EQ(f.run(".ri 1d1+4 哥布林"), "init.rolled");
    auto read = [&] {
        return json::parse(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "init", f.msg.adapterId));
    };
    ASSERT_EQ(read()[0]["name"].get<std::string>(), "哥布林");
    ASSERT_EQ(read()[0]["val"].get<int>(), 5);
    ASSERT_EQ(f.run(".ri 2d1 3#敌人"), "init.rolled_multi");
    auto list = read();
    ASSERT_EQ(list.size(), size_t(4));
    for (size_t i = 1; i < list.size(); ++i) ASSERT_EQ(list[i]["val"].get<int>(), 2);
    ASSERT_EQ(f.run(".ri +1d1 援军"), "init.rolled");
    const int value = read().back()["val"].get<int>();
    ASSERT_TRUE(value >= 2 && value <= 21);
    const auto before = read().dump();
    ASSERT_EQ(f.run(".ri bad#错误"), "dice.error.roll");
    ASSERT_EQ(read().dump(), before);
    ASSERT_EQ(f.run(".ri 0#错误"), "init.count_err");
    ASSERT_EQ(read().dump(), before);
    ASSERT_EQ(f.run(".ri 11#错误"), "init.count_exceeded");
    ASSERT_EQ(read().dump(), before);
    ASSERT_EQ(f.run(".ri 1d0 错误"), "dice.error.roll");
    ASSERT_EQ(read().dump(), before);
    ASSERT_EQ(f.run(".ri 2d1k1 2d1k1#增援"), "init.rolled_multi");
    ASSERT_EQ(read().back()["name"].get<std::string>(), "增援1");
    ASSERT_EQ(read().back()["val"].get<int>(), 1);
}

TEST(LegacyCommands, ObserverHelpAndTyposNeverJoin) {
    LegacyFixture f;
    f.msg.extra["role"] = "member";
    ASSERT_EQ(f.run(".ob"), "help.topic.ob");
    ASSERT_EQ(f.run(".ob typo"), "help.topic.ob");
    ASSERT_EQ(f.run(".ob list"), "ob.empty");
    ASSERT_EQ(f.run(".ob join"), "ob.joined");
    ASSERT_EQ(f.run(".ob clr"), "gate.no_perm");
    ASSERT_EQ(f.run(".ob exit"), "ob.exit");
}

TEST(LegacyCommands, InitiativeTranslationDoesNotRepeatTheTotal) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    const auto output = f.run(".ri 1d1+4 哥布林");
    ASSERT_TRUE(output.find("哥布林") != std::string::npos);
    ASSERT_TRUE(output.find("=5") != std::string::npos);
    ASSERT_TRUE(output.find("=5=5") == std::string::npos);
    ASSERT_TRUE(output.find("{roll}") == std::string::npos);
}

TEST(LegacyCommands, ObserverGmCanClearOnlyTheirOwnSession) {
    LegacyFixture f;
    f.msg.extra["role"] = "member";
    f.router.setGameConf({
        [](const std::string& scope, const std::string& key) {
            return scope == "game:2000" && key == "__gms" ? std::string("[\"1000\"]") : std::string();
        }, {}, {}
    });
    ASSERT_EQ(f.run(".ob join"), "ob.joined");
    ASSERT_EQ(f.run(".ob clr"), "ob.cleared");
    ASSERT_EQ(f.run(".ob list"), "ob.empty");
    f.msg.targetId = "3000";
    ASSERT_EQ(f.run(".ob clr"), "gate.no_perm");
    ASSERT_EQ(f.run(".ob off"), "gate.no_perm");
}

TEST(LegacyCommands, GroupTermsValidateAllArgumentsBeforeWriting) {
    LegacyFixture f;
    ASSERT_EQ(f.run(".group +禁用回复 -禁用help"), "group.term_set\ngroup.term_cleared");
    ASSERT_TRUE(f.router.isReplyDisabledFor(f.msg.platform, f.msg.targetId, f.msg.adapterId));
    ASSERT_EQ(f.run(".group -禁用回复+未知词"), "group.term_unknown");
    ASSERT_TRUE(f.router.isReplyDisabledFor(f.msg.platform, f.msg.targetId, f.msg.adapterId));
    ASSERT_EQ(f.run(".group -禁用回复+禁用help"), "group.term_cleared\ngroup.term_set");
    ASSERT_FALSE(f.router.isReplyDisabledFor(f.msg.platform, f.msg.targetId, f.msg.adapterId));
    ASSERT_EQ(f.run(".group nonsense"), "group.usage");
}

TEST(LegacyCommands, LocalGroupQueryDoesNotGrantWritePermission) {
    LegacyFixture f;
    f.msg.extra["role"] = "member";
    f.setting("replyDisabled", "1");
    ASSERT_EQ(f.run(".group"), "group.info");
    ASSERT_EQ(f.run(".group state"), "group.info");
    ASSERT_EQ(f.run(".group clr"), "gate.no_perm");
    ASSERT_EQ(f.run(".group -禁用回复"), "gate.no_perm");
    ASSERT_TRUE(f.router.isReplyDisabledFor(f.msg.platform, f.msg.targetId, f.msg.adapterId));
}

TEST(LegacyCommands, TargetedGroupNeverBorrowsTheSendingGroupRole) {
    LegacyFixture f;
    f.i18n.setOverride(Locale::kZhHans, "group.target_result", "[{group}] {result}");
    f.router.setGroupSettingFor(f.msg.platform, "3000", "name", "另一群", f.msg.adapterId);
    // Admin in 2000 is not proof of admin in 3000.
    ASSERT_EQ(f.run(".group 3000 +禁用回复"), "[3000] gate.no_perm");
    ASSERT_FALSE(f.router.isReplyDisabledFor(f.msg.platform, "3000", f.msg.adapterId));
    f.master();
    ASSERT_EQ(f.run(".group 3000 +禁用回复"), "[3000] group.term_set");
    ASSERT_TRUE(f.router.isReplyDisabledFor(f.msg.platform, "3000", f.msg.adapterId));
    ASSERT_FALSE(f.router.isReplyDisabledFor(f.msg.platform, "2000", f.msg.adapterId));
    f.router.setGroupSettingFor(f.msg.platform, "3000", "locked", "1", f.msg.adapterId);
    ASSERT_EQ(f.run(".group 3000 clr"), "[3000] gate.no_perm");
    ASSERT_TRUE(f.router.isReplyDisabledFor(f.msg.platform, "3000", f.msg.adapterId));
    ASSERT_EQ(f.run(".group 4000 +禁用回复"), "group.not_found");
}

TEST(LegacyCommands, GroupAllAndPrivateTargetAreAccountScoped) {
    LegacyFixture f;
    f.router.setGroupSettingFor(f.msg.platform, "3000", "name", "另一群", f.msg.adapterId);
    f.router.setGroupSettingFor(f.msg.platform, "4000", "name", "别的账号", "other-account");
    GroupSettingRow shared;
    shared.platform = f.msg.platform; shared.groupId = "4000";
    shared.key = "name"; shared.value = "别的账号的共享元数据";
    f.db.getStorage()->insert(shared);
    ASSERT_EQ(f.run(".group all +禁用回复"), "gate.no_perm");
    f.master();
    f.run(".group all +禁用回复");
    ASSERT_TRUE(f.router.isReplyDisabledFor(f.msg.platform, "2000", f.msg.adapterId));
    ASSERT_TRUE(f.router.isReplyDisabledFor(f.msg.platform, "3000", f.msg.adapterId));
    ASSERT_FALSE(f.router.isReplyDisabledFor(f.msg.platform, "4000", "other-account"));
    ASSERT_FALSE(f.router.isReplyDisabledFor(f.msg.platform, "4000", f.msg.adapterId));
    ASSERT_EQ(f.run(".group 4000 +禁用回复"), "group.not_found");
    f.msg.type = MessageType::kPrivate;
    f.msg.targetId = f.msg.senderId;
    f.run(".group 3000 -禁用回复");
    ASSERT_FALSE(f.router.isReplyDisabledFor(f.msg.platform, "3000", f.msg.adapterId));
    ASSERT_TRUE(f.router.isReplyDisabledFor(f.msg.platform, "2000", f.msg.adapterId));
    ASSERT_EQ(f.run(".group all clr"), "group.usage");
}

TEST(LegacyCommands, OfficialLocalRoleFallbackDoesNotGrantRemoteAccess) {
    LegacyFixture f;
    f.msg.platform = "qq_official";
    f.msg.extra["role"] = "member";
    f.router.setGroupSettingFor(f.msg.platform, "3000", "name", "另一群", f.msg.adapterId);
    f.run(".group 3000 +禁用回复");
    ASSERT_FALSE(f.router.isReplyDisabledFor(f.msg.platform, "3000", f.msg.adapterId));
}

TEST(LegacyCommands, GroupClearMasksLegacyWithoutTouchingOtherAccountsOrLogs) {
    LegacyFixture f;
    f.master();
    GroupSettingRow legacy;
    legacy.platform = f.msg.platform; legacy.groupId = f.msg.targetId;
    legacy.key = "replyDisabled"; legacy.value = "1";
    f.db.getStorage()->insert(legacy);
    legacy.key = "rollEnabled"; legacy.value = "0";
    f.db.getStorage()->insert(legacy);
    ASSERT_EQ(f.run(".log new 保留日志"), "log.new");
    f.setting("replyDisabled", "1");
    f.setting("name", "保留群名");
    f.setting("pluginEnabled", "0");
    f.setting("welcome", "旧欢迎");
    ASSERT_EQ(f.run(".group clr"), "group.cleared");
    ASSERT_TRUE(f.router.groupFeatureEnabled(f.msg, "reply"));
    ASSERT_TRUE(f.router.groupFeatureEnabled(f.msg, "roll"));
    ASSERT_TRUE(f.router.groupFeatureEnabled(f.msg, "plugin"));
    ASSERT_TRUE(f.router.isLogRecording(f.msg));
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "name", f.msg.adapterId), "保留群名");
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "welcome", f.msg.adapterId), "");
    ASSERT_TRUE(f.router.isReplyDisabledFor(f.msg.platform, f.msg.targetId, "other-account"));
    f.db.close();
    ASSERT_TRUE(f.db.open(u8str(f.dir.path / "test.db")));
    ASSERT_TRUE(f.router.groupFeatureEnabled(f.msg, "reply"));
    ASSERT_TRUE(f.router.groupFeatureEnabled(f.msg, "roll"));
    ASSERT_TRUE(f.router.isLogRecording(f.msg));
}

TEST(LegacyCommands, StatusBarReadsHpAndItsMaximumFromTheCard) {
    LegacyFixture f;
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "hp", 8);
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "hpmax", 12);
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "临时生命值", 2);
    const auto filled = f.router.resolveBarAttributes(f.msg, "[[bar:HP|{hp}|{hpmax}]] 旁边 {hp}");
    ASSERT_EQ(filled, std::string("[[bar:HP|10|12]] 旁边 {hp}"));
    const auto drawn = presentation::expandComponents(
        filled, PresentationStyle::kTraditional, ContentFormat::kPlainText);
    ASSERT_EQ(drawn.text, std::string("HP 10/12 旁边 {hp}"));
    // 理智上限不依赖当前理智：没有克苏鲁神话时按 99 计算。当前值缺失则保持原样。
    ASSERT_EQ(f.router.resolveBarAttributes(f.msg, "[[bar:SAN|{san}|{sanmax}]]"),
        std::string("[[bar:SAN|{san}|99]]"));
}

TEST(LegacyCommands, SetcocHelpListsEveryRuleWithoutChangingSettingsOrRequiringAdmin) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.setting("cocRule", "3");
    f.msg.extra["role"] = "member";
    for (const auto* command : {".setcoc help", ".setcoc list", ".help setcoc", "/setcoc ?"}) {
        const auto reply = f.run(command);
        for (int rule = 0; rule <= 7; ++rule)
            ASSERT_NE(reply.find(std::to_string(rule)), std::string::npos);
        ASSERT_NE(reply.find("D<A/10"), std::string::npos);
        ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "cocRule", f.msg.adapterId), "3");
    }
}

TEST(AutoCleanup, LocalRetentionPreservesCardsRulesPermissionsAndOtherAccounts) {
    LegacyFixture f;
    auto* st = f.db.getStorage();
    const std::string old = "2020-01-01T00:00:00.000Z";
    PlayerProfileRow profile; profile.platform = f.msg.platform; profile.userId = f.msg.senderId;
    profile.createdAt = old; profile.lastCmdAt = old; profile.lastSeenAt = old;
    st->insert(profile);
    auto trusted = profile; trusted.userId = "trusted"; trusted.trustLevel = 1; st->insert(trusted);
    auto talking = profile; talking.userId = "talking"; talking.lastSeenAt = utils::nowIso8601(); st->insert(talking);
    f.cards.setAttr(f.msg.senderId, f.msg.targetId, "HP", 10);
    f.setting("lastCommandAt", old); f.setting("lastSeenAt", old); f.setting("cocRule", "4"); f.setting("enabled", "0");
    f.router.setGroupSettingFor(f.msg.platform, f.msg.targetId, "lastSeenAt", utils::nowIso8601(), "other");
    ScheduledTaskRow task; task.name = "existing"; task.enabled = 1; task.action = "leave"; task.targetId = "*";
    st->insert(task);
    const auto counts = f.router.cleanupLocalRecords(30, 30);
    ASSERT_EQ(counts.first, 1); ASSERT_EQ(counts.second, 1);
    ASSERT_EQ(st->count<PlayerProfileRow>(), 2);
    ASSERT_EQ(f.cards.getAttr(f.msg.senderId, f.msg.targetId, "HP").value_or(0), 10);
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "cocRule", f.msg.adapterId), "4");
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "enabled", f.msg.adapterId), "0");
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "__recordExpired", f.msg.adapterId), "1");
    ASSERT_NE(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "__recordExpired", "other"), "1");
    ASSERT_EQ(st->get_all<ScheduledTaskRow>().front().enabled, 1);
    ASSERT_EQ(st->get_all<ScheduledTaskRow>().front().name, "existing");
    ASSERT_EQ(f.router.cleanupLocalRecords(30, 30).second, 0);
    f.router.recordPlayerActivity(f.msg, false);
    ASSERT_EQ(f.router.getGroupSettingFor(f.msg.platform, f.msg.targetId, "__recordExpired", f.msg.adapterId), "0");
    ASSERT_EQ(f.router.cleanupLocalRecords(30, 30).second, 0);
}

TEST(AutoCleanup, MissingHistoryAndProtectedGroupsNeverQualifyForInactivity) {
    LegacyFixture f;
    const auto old = "2020-01-01T00:00:00.000Z";
    f.router.setGroupSettingFor(f.msg.platform, f.msg.targetId, "lastCommandAt", old);
    ASSERT_FALSE(f.router.groupCommandIdleDays(f.msg.platform, f.msg.targetId, f.msg.adapterId) >= 30);
    f.setting("lastCommandAt", old);
    ASSERT_TRUE(f.router.groupCommandIdleDays(f.msg.platform, f.msg.targetId, f.msg.adapterId) >= 30);
    ASSERT_FALSE(f.router.groupCommandIdleDays(f.msg.platform, f.msg.targetId, "other") >= 30);
    for (const auto* key : {"cleanupExempt", "locked", "activeLog"}) {
        f.setting(key, "1");
        ASSERT_TRUE(f.router.groupCleanupExempt(f.msg.platform, f.msg.targetId, f.msg.adapterId));
        ASSERT_EQ(f.router.cleanupLocalRecords(0, 30).second, 0);
        f.setting(key, "");
    }
    f.setting("lastCommandAt", "broken");
    ASSERT_FALSE(f.router.groupCommandIdleDays(f.msg.platform, f.msg.targetId, f.msg.adapterId) >= 30);
    ASSERT_EQ(f.router.cleanupLocalRecords(0, 30).second, 0);
}

TEST(RollReply, NumbersInsideTheReasonStayInTheReason) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "R:{res}|{reason}");
    // 数字后紧跟文字：整段是理由，掷默认骰。
    for (const auto* in : {".r 1次掷骰", ".r1次掷骰", ".r 3次攻击"}) {
        const auto reply = f.run(in);
        ASSERT_TRUE(reply.rfind("R:D100=", 0) == 0);
        ASSERT_TRUE(reply.ends_with(std::string(in).find("3") != std::string::npos ? "|3次攻击" : "|1次掷骰"));
    }
    // .rd 后接空格：d 是默认骰，后面整段是理由（不能被接成 d1）。
    const auto rd = f.run(".rd 1次掷骰");
    ASSERT_TRUE(rd.rfind("R:D100=", 0) == 0);
    ASSERT_TRUE(rd.ends_with("|1次掷骰"));
    ASSERT_TRUE(f.run(".rd 攻击").ends_with("|攻击"));
    // 明确的表达式照旧。
    ASSERT_TRUE(f.run(".r 1d1 打了3次").ends_with("1|打了3次"));
    ASSERT_TRUE(f.run(".rd测试").ends_with("|测试"));
}

TEST(RollReply, TextGluedToTheRollCommandIsTheReason) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "R:{res}|{reason}");
    // 与补上空格的写法相同：掷默认骰，文字是原因，不当作技能检定。
    for (const auto& [in, reason] : std::vector<std::pair<std::string, std::string>>{
             {".r侦查", "侦查"}, {".R侦查60", "侦查60"}, {".r他走了2步 停下", "他走了2步 停下"}}) {
        const auto reply = f.run(in);
        ASSERT_TRUE(reply.rfind("R:D100=", 0) == 0);
        ASSERT_TRUE(reply.ends_with("|" + reason));
    }
    ASSERT_EQ(f.run(".rh侦查"), f.run(".rh 侦查"));
    // 人物卡上有同名技能时仍掷默认骰，不取技能值。
    ASSERT_FALSE(f.run(".st 手枪60").empty());
    for (const auto* in : {".r手枪", ".r 手枪"}) {
        const auto reply = f.run(in);
        ASSERT_TRUE(reply.rfind("R:D100=", 0) == 0);
        ASSERT_TRUE(reply.ends_with("|手枪"));
    }
    ASSERT_TRUE(f.run(".r 手枪 射击").ends_with("|手枪 射击"));
    // 用 & 明确绑定过的名称仍取绑定的式子。
    ASSERT_FALSE(f.run(".st &伤害=9").empty());
    ASSERT_TRUE(f.run(".r 伤害").rfind("R:D100=", 0) == std::string::npos);
    ASSERT_EQ(f.run(".r伤害"), f.run(".r 伤害"));
    for (const std::string reason : {"手枪+10", "手枪 1d6", "手枪*2 射击", "手枪#2", "（测试）", "手枪？！"}) {
        const auto reply = f.run(".r" + reason);
        ASSERT_TRUE(reply.rfind("R:D100=", 0) == 0);
        ASSERT_TRUE(reply.ends_with("|" + reason));
    }
    // 插件登记了完整的词时归插件；.h 后直接跟文字仍不是暗骰。
    ASSERT_NE(f.run(".h侦查"), f.run(".h 侦查"));
    f.router.setPluginCommandClaim([](const Message&, const std::string& body) { return body == "r侦查"; });
    ASSERT_TRUE(f.run(".r侦查").empty());
}

TEST(RollReply, CharacterAttributesAreUsedOnlyInExpressionsWithDice) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "R:{res}|{reason}");
    ASSERT_FALSE(f.run(".st 手枪345 力量50").empty());
    const auto check = [&](const std::string& in, bool ok, const std::string& reply) {
        if (!ok) std::cout << in << " -> " << reply << "\n";
        ASSERT_TRUE(ok);
    };
    f.cfg.set<std::string>("dice/expression_mode", "custom");
    for (const auto& order : {json::array({"dicenext", "onedice", "dicescript"}), json::array({"dicenext"})}) {
        f.cfg.set<json>("dice/expression_order", order);
        for (const std::string space : {"", " "}) {
            // 有骰子：代入人物卡数值。
            for (const std::string expr : {"1d手枪", "2d手枪", "手枪+1d10", "(手枪+力量)/2+1d10"}) {
                const auto reply = f.run(".r" + space + expr + " 射击");
                check(expr, reply.rfind("R:" + expr + "=", 0) == 0 && reply.ends_with("|射击"), reply);
            }
            check("手枪+1d1", f.run(".rs" + space + "手枪+1d1").find("346") != std::string::npos, f.run(".rs" + space + "手枪+1d1"));
            check("2#", f.run(".r" + space + "2#手枪+1d1").find("346") != std::string::npos, f.run(".r" + space + "2#手枪+1d1"));
            // 没有骰子，或名称不在人物卡上：掷默认骰，文字是原因。
            for (const std::string text : {"手枪", "手枪+1", "手枪*2 射击", "(手枪+力量)/2 平均", "手枪 射击", "步枪", "步枪+1",
                                           "步枪+1d10", "手枪+步枪+1d10", "手枪 1d6", "手枪#2"}) {
                const auto reply = f.run(".r" + space + text);
                check(text, reply.ends_with("|" + text) && reply.find("345") == std::string::npos, reply);
            }
            const auto missing = f.run(".r" + space + "2d步枪 射击");
            check("2d步枪", missing.ends_with("|步枪 射击") && missing.find("2d步枪") == std::string::npos, missing);
        }
        check(".rd手枪", f.run(".rd手枪").ends_with("|手枪"), f.run(".rd手枪"));
        check("5+3", f.run(".r 5+3").find("8") != std::string::npos, f.run(".r 5+3"));
    }
}

// 首选 OneDice 或 DiceScript 时，各指令的写法与青果骰、海豹一致；单独使用与排在最前时相同。
TEST(RollReply, LeadEngineDecidesHowCommandsReadExpressions) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "R:{res}|");
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result_reason", "R:{res}|{reason}");
    f.i18n.setOverride(Locale::kZhHans, "initiative.result", "I:{expr}|{name}");
    f.cfg.set<std::string>("dice/expression_mode", "custom");
    struct Case { const char* input; const char* start; const char* end; };
    const auto check = [&](const json& order, const std::vector<Case>& cases) {
        f.cfg.set<json>("dice/expression_order", order);
        ASSERT_FALSE(f.run(".st 手枪345 力量50 侦查60").empty());
        for (const auto& [input, start, end] : cases) {
            const auto reply = f.run(input);
            const bool ok = reply.starts_with(start) && reply.ends_with(end);
            if (!ok) std::cout << order.dump() << " " << input << " -> " << reply << std::endl;
            ASSERT_TRUE(ok);
        }
    };
    for (const auto& order : {json::array({"dicescript"}), json::array({"dicescript", "dicenext", "onedice"})})
        check(order, {
            {".r 手枪+1", "R:手枪+1=345+1=346|", "|"}, {".r手枪*2 射击", "R:手枪*2=345*2=690|射击", "|射击"},
            {".r 手枪+1d1 射击", "R:手枪+1d1=345[手枪]+1[1d1]=346|", "|射击"}, {".r 手枪", "R:D100=", "|手枪"},
            {".r 1d手枪", "R:1d=", "|手枪"}, {".rd手枪", "R:", "|手枪"}, {".r 2d1+3 攻击", "R:2d1+3=2[2d1=1+1]+3=5|", "|攻击"},
            {".r $t1=5", "R:D100=", "|$t1=5"}, {".r $t1+1", "R:$t1+1=5+1=6|", "|"},
            {".ww 3 攻击", "R:3a10k8m10=", "|攻击"}, {".text {力量+1}", "51", "51"},
            {".r ceil(7/2)", "R:ceil(7/2)=", "=3|"},
        });
    for (const auto& order : {json::array({"onedice"}), json::array({"onedice", "dicenext", "dicescript"})})
        check(order, {
            {".r 手枪+1", "R:手枪(345)+1=345+1=346|", "|"}, {".r手枪*2 射击", "R:手枪(345)*2=345*2=690|", "|射击"},
            {".r 1d手枪 射击", "R:1d手枪(345)=", "|射击"}, {".r 2d1+3 攻击", "R:2D1+3={1+1}(2)+3=5|", "|攻击"},
            {".r 步枪", "R:1D100=", "|步枪"}, {".rf 潜行", "R:4df=", "|潜行"}, {".r attack", "R:1D100=", "|attack"},
        });
}

TEST(RollReply, FallbackChainKeepsFormsOnlyLaterEnginesKnow) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "{res}|");
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result_reason", "{res}|{reason}");
    ASSERT_FALSE(f.run(".st 力量50").empty());
    const auto starts = [&](const std::string& input, const std::string& start, const std::string& end) {
        const auto reply = f.run(input);
        const bool ok = reply.starts_with(start) && reply.ends_with(end);
        if (!ok) std::cout << input << " -> " << reply << std::endl;
        ASSERT_TRUE(ok);
    };
    starts(".r 1d1+4df", "1D1+4DF=", "|");
    starts(".r 1d20优势", "2D20kh=", "|");
    starts(".r 1d1>0?7:8", "1d1>0?7:8=", "=7|");
    starts(".r b力量", "D100=", "|b力量");
    starts(".r 4d1kh3", "4d1kh3=", "=3|");
}

TEST(LegacyCommandBehaviour, CardValuesAcceptFullExpressions) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    for (const auto* mode : {"enhanced", "original"}) {
        f.cfg.set<std::string>("dice/expression_mode", mode);
        ASSERT_FALSE(f.run(".st 力量60 敏捷40").empty());
        const auto value = [&](const std::string& input, const std::string& expected) {
            f.run(".st " + input);
            const auto reply = f.run(".st show 力量");
            if (!reply.ends_with("：" + expected)) std::cout << mode << " " << input << " -> " << reply << std::endl;
            ASSERT_TRUE(reply.ends_with("：" + expected));
        };
        value("力量-(1d1+1)", "58");
        value("力量 +2d1", "60");
        value("力量+=5", "65");
        value("力量*2", "130");
        value("力量/2", "65");
        value("力量+敏捷", "105");
        value("力量=(2d1+6)*5", "40");
        value("力量+3d1k1", "41");
        value("力量-1d1+4", "44");
        value("力量-3d1k1+1", "44");
        value("力量*2+2", "90");
        value("力量+敏捷-2d1", "128");
        value("力量50敏捷60", "50");
    }
}

TEST(LegacyCommandBehaviour, HiddenDicePoolIsSentPrivately) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    ASSERT_EQ(f.run(".wwh 5"), f.run(".rh 1d6"));
    ASSERT_EQ(f.run(".dxh 4c8"), f.run(".rh 1d6"));
}

TEST(LegacyCommandBehaviour, DndChecksDeriveSkillsAndSavingThrows) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dnd.rc.result", "{mod}");
    f.cfg.set<std::string>("dice/expression_mode", "custom");
    f.cfg.set<json>("dice/expression_order", json::array({"dicescript"}));
    ASSERT_FALSE(f.run(".setdnd on").empty());
    ASSERT_FALSE(f.run(".st 力量16 敏捷14 熟练2 运动*:0").empty());
    ASSERT_EQ(f.run(".rc 运动"), "+5");
    ASSERT_EQ(f.run(".rc 隐匿"), "+2");
    ASSERT_EQ(f.run(".rc 力量豁免"), "+3");
    ASSERT_EQ(f.run(".rc 1d1+力量"), "+4");
    ASSERT_TRUE(f.run(".r 1d1+力量调整值+熟练").find("=6") != std::string::npos);
}

TEST(RollReply, OriginalDiceFormsWorkInEveryMode) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result", "{res}|");
    f.i18n.setOverride(Locale::kZhHans, "dice.roll.result_reason", "{res}|{reason}");
    for (const auto* mode : {"enhanced", "compatible", "original"}) {
        f.cfg.set<std::string>("dice/expression_mode", mode);
        const std::pair<const char*, const char*> cases[] = {
            {".r 2d+3", "2D100+3="}, {".r 1d6+d+5", "1D6+D100+5="}, {".r 4d6k3", "4D6K3="}, {".r 4d6k", "4D6K1="},
            {".r b2", "B2="}, {".r p", "P="}, {".r 4df", "4DF=["}, {".r df+3", "4DF+3=["}, {".r 3d6x2", "3D6*2=("},
            {".rd+5", "D100+5="}, {".r d*2", "D100*2="},
        };
        for (const auto& [input, start] : cases) {
            const auto reply = f.run(input);
            const bool ok = reply.starts_with(start) && reply.ends_with("|");
            if (!ok) std::cout << mode << " " << input << " -> " << reply << std::endl;
            ASSERT_TRUE(ok);
        }
        ASSERT_TRUE(f.run(".r b").find("[奖励骰:") != std::string::npos);
        ASSERT_TRUE(f.run(".r 4d6k3x2 伤害").ends_with("|伤害"));
    }
    ASSERT_FALSE(f.run(".set 20").empty());
    ASSERT_TRUE(f.run(".r 2d+3").starts_with("2D20+3="));
}

TEST(RollReply, RadKeepsSentencesWithNumbersAsTheReason) {
    LegacyFixture f;
    ASSERT_TRUE(f.i18n.load());
    auto lines = [](const std::string& s) { return 1 + std::count(s.begin(), s.end(), '\n'); };
    // 理由句子里的数字不能被当成「技能 + 成功率」，否则会多出一行 .r。
    for (const auto* in : {".rad 打了3次怪", ".rad 他走了2步", ".rad 打了 3 次"}) {
        const auto reply = f.run(in);
        ASSERT_EQ(lines(reply), 1);
        ASSERT_TRUE(reply.find(std::string(in).substr(5)) != std::string::npos);
    }
    // 指定技能时仍是 .r + .ra 合并（两行，同一个骰值）。
    ASSERT_EQ(lines(f.run(".rad 侦查50")), 2);
    ASSERT_EQ(lines(f.run(".rad 侦查50 搜查书房")), 2);
    ASSERT_EQ(lines(f.run(".rad 侦查")), 2);
}
