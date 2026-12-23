// 跑团日志里的 commandInfo（掷骰指令的结构化结果）。
//
// 染色器的「回声工坊」导出靠它生成 <dice>:(名称,面数,检定值,出目) 和
// <hitpoint>:(…) 动画行——光看回复文本猜不出面数和出目。字段形状照海豹
// （dice/ext_coc7.go 等处的 ctx.CommandInfo），染色器那边不用为 DN 另写一套。
//
// 这里守四件事：各指令记下的形状对得上海豹；暗骰不记（否则群里那条回执的
// 点数会从日志漏出去）；三种上传载荷和云日志直播都带着它；给旧 logs.db
// 加这一列不会让 sync_schema 删表重建、把日志全丢掉。

#include "test_framework.h"
#include "core/command_router.h"
#include "service/log_service.h"
#include "service/live_log_service.h"
#include <sqlite3.h>
#include "storage/group_account_settings.h"

#include <chrono>
#include <filesystem>

using namespace dice;

namespace {

struct InfoTestDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("dicenext-log-cmdinfo-test-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
    InfoTestDir() {
        if (!std::filesystem::create_directory(path))
            throw std::runtime_error("cannot create test directory");
    }
    ~InfoTestDir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};

struct InfoFixture {
    InfoTestDir dir;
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

    InfoFixture() {
        if (!db.open(u8str(dir.path / "test.db")))
            throw std::runtime_error("cannot open test database");
        cfg.resetDefault();
        msg.platform = "onebot_v11";
        msg.adapterId = "log-cmdinfo-test";
        msg.selfId = "9000";
        msg.senderId = "1000";
        msg.senderName = "希亚";
        msg.targetId = "2100";
        msg.type = MessageType::kGroup;
        msg.extra = {{"role", "admin"}};
        setAccountGroupSetting(*db.getStorage(), msg.adapterId, msg.platform,
            msg.targetId, msg.targetId, "logTimerOff", "1");
    }
    /// 跑一条指令并取走它的 commandInfo（和 main.cpp 一样紧跟 handleMessage）。
    json run(const std::string& content, std::string* reply = nullptr) {
        msg.content = content;
        std::string out = router.handleMessage(msg, Locale::kZhHans);
        if (reply) *reply = out;
        return router.takeCommandInfo();
    }
    /// 像真实管线那样：入站 + 骰娘回复（带 commandInfo）一起落日志。
    void exchange(const std::string& content) {
        std::string reply;
        json info = run(content, &reply);
        router.recordMessage(msg, reply, info);
    }
    auto messages() {
        return db.getLogStorage()->get_all<GameLogMessageRow>(
            sqlite_orm::order_by(&GameLogMessageRow::id));
    }
    int logId() { return db.getLogStorage()->get_all<GameLogRow>().front().id; }
};

} // namespace

TEST(LogCommandInfo, RollRecordsExpressionAndNumericResult) {
    InfoFixture f;
    json info = f.run(".r 3d6 潜行");
    ASSERT_EQ(info.value("cmd", std::string()), "roll");
    ASSERT_EQ(info.value("pcName", std::string()), "希亚");
    ASSERT_EQ(info["items"].size(), size_t(1));
    const auto& item = info["items"][0];
    ASSERT_EQ(item.value("expr", std::string()), "3d6");
    ASSERT_EQ(item.value("reason", std::string()), "潜行");
    ASSERT_TRUE(item["result"].is_number_integer());
    const int result = item["result"].get<int>();
    ASSERT_TRUE(result >= 3 && result <= 18);
}

TEST(LogCommandInfo, MultiRollRecordsOneItemPerRound) {
    InfoFixture f;
    json info = f.run(".r 3#d20");
    ASSERT_EQ(info.value("cmd", std::string()), "roll");
    ASSERT_EQ(info["items"].size(), size_t(3));
    for (const auto& item : info["items"]) ASSERT_EQ(item.value("expr", std::string()), "d20");
}

TEST(LogCommandInfo, CheckUsesSealShapeWithVersion101) {
    // version=101 让染色器输出「检定值,出目」；不带的话它会按旧格式把
    // 属性值当检定值、检定值当出目，动画里的数字全错。
    InfoFixture f;
    json info = f.run(".ra 侦查50");
    ASSERT_EQ(info.value("cmd", std::string()), "ra");
    ASSERT_EQ(info.value("rule", std::string()), "coc7");
    ASSERT_EQ(info["items"].size(), size_t(1));
    const auto& item = info["items"][0];
    ASSERT_EQ(item.value("expr2", std::string()), "侦查");
    ASSERT_EQ(item["checkVal"].get<int>(), 50);
    ASSERT_EQ(item["version"].get<int>(), 101);
    const int outcome = item["outcome"].get<int>();
    ASSERT_TRUE(outcome >= 1 && outcome <= 100);
    const int rank = item["rank"].get<int>();
    ASSERT_TRUE(rank == -2 || rank == -1 || (rank >= 1 && rank <= 4));
}

TEST(LogCommandInfo, MultiCheckKeepsEveryRound) {
    InfoFixture f;
    json info = f.run(".ra 3#侦查50");
    ASSERT_EQ(info.value("cmd", std::string()), "ra");
    ASSERT_EQ(info["items"].size(), size_t(3));
}

TEST(LogCommandInfo, SanityCheckRecordsOldAndNewSanity) {
    InfoFixture f;
    json info = f.run(".sc 1/1d6 60");
    ASSERT_EQ(info.value("cmd", std::string()), "sc");
    const auto& item = info["items"][0];
    ASSERT_EQ(item["sanOld"].get<int>(), 60);
    ASSERT_EQ(item["exprs"][0].get<std::string>(), "D100");
    ASSERT_EQ(item["exprs"][1].get<std::string>(), "1");
    ASSERT_EQ(item["exprs"][2].get<std::string>(), "1d6");
    const int sanNew = item["sanNew"].get<int>();
    ASSERT_TRUE(sanNew >= 54 && sanNew <= 59);
}

TEST(LogCommandInfo, HitPointChangeRecordsOldAndNewValue) {
    InfoFixture f;
    json set = f.run(".st 生命值10");
    ASSERT_TRUE(set.is_null());   // 直接设值不是增减，海豹也不记
    json info = f.run(".st 生命值-3");
    ASSERT_EQ(info.value("cmd", std::string()), "st");
    ASSERT_EQ(info["items"].size(), size_t(1));
    const auto& item = info["items"][0];
    ASSERT_EQ(item.value("attr", std::string()), "hp");
    ASSERT_EQ(item["valOld"].get<int>(), 10);
    ASSERT_EQ(item["valNew"].get<int>(), 7);
}

TEST(LogCommandInfo, HiddenRollsLeaveNothingBehind) {
    InfoFixture f;
    ASSERT_TRUE(f.run(".rh d100").is_null());
    ASSERT_TRUE(f.run(".rah 侦查50").is_null());
}

TEST(LogCommandInfo, NonDiceCommandsCarryNone) {
    InfoFixture f;
    f.run(".r d100");
    ASSERT_TRUE(f.run(".jrrp").is_null());   // 上一条的结果不能串到下一条
}

TEST(LogCommandInfo, EveryUploadFormatCarriesIt) {
    InfoFixture f;
    std::string reply;
    f.run(".log new 回声工坊", &reply);
    ASSERT_EQ(reply, "log.new");
    f.exchange(".r d100");

    const auto rows = f.messages();
    ASSERT_EQ(rows.size(), size_t(2));
    ASSERT_TRUE(rows[0].commandInfo.empty());          // 玩家那行没有
    ASSERT_FALSE(rows[1].commandInfo.empty());         // 骰娘回复那行有

    json items = logsvc::renderSealItems(f.db, f.logId(), &f.cfg, f.msg.selfId);
    ASSERT_TRUE(items[0]["commandInfo"].is_null());
    ASSERT_EQ(items[1]["commandInfo"].value("cmd", std::string()), "roll");

    const auto parquetRows = logsvc::renderLogRows(f.db, f.logId(), &f.cfg, f.msg.selfId);
    ASSERT_EQ(parquetRows[0].commandInfo, "");
    ASSERT_EQ(json::parse(parquetRows[1].commandInfo).value("cmd", std::string()), "roll");
}

TEST(LogCommandInfo, LiveOutboxCarriesIt) {
    InfoFixture f;
    std::string reply;
    f.run(".log new 直播", &reply);
    ASSERT_EQ(reply, "log.new");
    const auto path = u8str(f.dir.path / "logs.db");
    LiveLogService live(path, f.cfg);
    live.stop();
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
    struct Close { sqlite3* db; ~Close() { sqlite3_close(db); } } close{raw};
    const auto sql = "INSERT INTO live_sessions(log_id,adapter,platform,bot,key,url,token,msg_prefix) VALUES(" +
        std::to_string(f.logId()) + ",'test','onebot_v11','9000','Abcd','','','ci-')";
    ASSERT_EQ(sqlite3_exec(raw, sql.c_str(), nullptr, nullptr, nullptr), SQLITE_OK);
    f.exchange(".r d100");

    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(raw,
        "SELECT coalesce(json_extract(event,'$.item.commandInfo.cmd'),'') FROM live_outbox ORDER BY seq",
        -1, &stmt, nullptr), SQLITE_OK);
    std::vector<std::string> cmds;
    while (sqlite3_step(stmt) == SQLITE_ROW)
        cmds.emplace_back(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)));
    sqlite3_finalize(stmt);
    ASSERT_EQ(cmds.size(), size_t(2));
    ASSERT_EQ(cmds[0], "");
    ASSERT_EQ(cmds[1], "roll");
}

TEST(LogCommandInfo, OldLiveTriggerIsReplaced) {
    // 已开过云日志的实例，logs.db 里留着旧触发器；CREATE TRIGGER IF NOT EXISTS
    // 不会替换它，升级后直播就一直不带 commandInfo。
    InfoFixture f;
    const auto path = u8str(f.dir.path / "logs.db");
    { LiveLogService live(path, f.cfg); live.stop(); }
    sqlite3* raw = nullptr;
    ASSERT_EQ(sqlite3_open(path.c_str(), &raw), SQLITE_OK);
    struct Close { sqlite3* db; ~Close() { sqlite3_close(db); } } close{raw};
    ASSERT_EQ(sqlite3_exec(raw, "DROP TRIGGER live_message_add;"
        "CREATE TRIGGER live_message_add AFTER INSERT ON game_log_messages BEGIN SELECT 1; END;",
        nullptr, nullptr, nullptr), SQLITE_OK);
    { LiveLogService live(path, f.cfg); live.stop(); }
    sqlite3_stmt* stmt = nullptr;
    ASSERT_EQ(sqlite3_prepare_v2(raw, "SELECT sql FROM sqlite_master WHERE name='live_message_add'",
        -1, &stmt, nullptr), SQLITE_OK);
    std::string sql = sqlite3_step(stmt) == SQLITE_ROW
        ? reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0)) : "";
    sqlite3_finalize(stmt);
    ASSERT_TRUE(sql.find("commandInfo") != std::string::npos);
}

TEST(LogCommandInfo, AddingTheColumnKeepsExistingTranscripts) {
    // sqlite_orm 遇到 NOT NULL 又没有缺省值的新列会删表重建；command_info
    // 必须带缺省值，旧日志才能原样留下。
    InfoTestDir dir;
    const auto dbPath = u8str(dir.path / "test.db");
    const auto logPath = u8str(dir.path / "logs.db");
    { Database db; ASSERT_TRUE(db.open(dbPath)); }
    {
        sqlite3* raw = nullptr;
        ASSERT_EQ(sqlite3_open(logPath.c_str(), &raw), SQLITE_OK);
        struct Close { sqlite3* db; ~Close() { sqlite3_close(db); } } close{raw};
        ASSERT_EQ(sqlite3_exec(raw,
            "ALTER TABLE game_log_messages DROP COLUMN command_info;"
            "INSERT INTO game_log_messages(log_id,message_id,sender,user_id,content,created_at,images)"
            " VALUES(1,'m1','希亚','1000','升级前的一句','2026-12-01T00:00:00Z','');",
            nullptr, nullptr, nullptr), SQLITE_OK);
    }
    Database db;
    ASSERT_TRUE(db.open(dbPath));
    const auto rows = db.getLogStorage()->get_all<GameLogMessageRow>();
    ASSERT_EQ(rows.size(), size_t(1));
    ASSERT_EQ(rows[0].content, "升级前的一句");
    ASSERT_EQ(rows[0].commandInfo, "");
}

TEST(LogRollStats, CollectsChecksPerCharacterFromStructuredResults) {
    const auto found = log_roll_stats::collect({
        R"({"cmd":"ra","rule":"coc7","pcName":"阿尔法","items":[{"expr2":"侦查60","rank":1},{"expr2":"侦察","rank":-1},{"expr2":"聆听","rank":4}]})",
        R"({"cmd":"sc","rule":"coc7","pcName":"阿尔法","items":[{"rank":-2,"sanOld":60,"sanNew":55}]})",
        R"({"cmd":"sc","rule":"coc7","pcName":"阿尔法","items":[{"rank":1,"sanOld":55,"sanNew":54}]})",
        R"({"cmd":"roll","pcName":"贝塔","items":[{"expr":"d20","result":7},{"expr":"d20","result":9}]})",
        R"({"cmd":"st","rule":"coc7","pcName":"伽马","items":[{"attr":"力量"}]})",
        "not json", R"({"cmd":"ra","pcName":"","items":[{"rank":1}]})", R"({"cmd":"ra","pcName":"德尔塔","items":"x"})",
    }, [](const std::string& s) { return s == "侦察" ? std::string("侦查") : s; });
    ASSERT_EQ(found.size(), size_t(2));
    const auto& a = found[0];
    ASSERT_EQ(a.name, std::string("阿尔法"));
    ASSERT_EQ(a.success, 3); ASSERT_EQ(a.critical, 1); ASSERT_EQ(a.failure, 2); ASSERT_EQ(a.fumble, 1);
    ASSERT_EQ(a.rate(), std::string("60%"));
    ASSERT_EQ(a.skills.size(), size_t(3));
    ASSERT_EQ(a.skills[0].name, std::string("侦查"));
    ASSERT_EQ(a.skills[0].success, 1); ASSERT_EQ(a.skills[0].failure, 1);
    ASSERT_EQ(a.sanBefore.value_or(0), 60); ASSERT_EQ(a.sanAfter.value_or(0), 54);
    ASSERT_EQ(found[1].rolls, 2); ASSERT_EQ(found[1].checks(), 0);
}

TEST(LogRollStats, StatShowsOwnCharacterAndWholePartyOnRequest) {
    InfoFixture f;
    ASSERT_TRUE(f.i18n.load());
    const auto has = [](const std::string& text, const std::string& part) { return text.find(part) != std::string::npos; };
    std::string reply;
    f.run(".log new 第一章");
    f.exchange(".jrrp");
    f.run(".log stat", &reply);
    ASSERT_TRUE(has(reply, "该日志没有检定或掷骰记录"));

    f.exchange(".ra(30)60");          // 预览不是检定，不应计入
    f.exchange(".ra 3#侦查60");
    f.exchange(".ra力量60");
    f.run(".log stat", &reply);
    ASSERT_TRUE(has(reply, "<希亚>"));
    ASSERT_TRUE(has(reply, "检定 4 次"));
    ASSERT_TRUE(has(reply, "侦查×"));
    ASSERT_TRUE(has(reply, ".log stat --all"));

    f.msg.senderId = "1001"; f.msg.senderName = "贝塔";
    f.run(".log stat 第一章", &reply);
    ASSERT_TRUE(has(reply, "<贝塔> 在该日志中没有检定或掷骰记录"));
    ASSERT_TRUE(has(reply, ".log stat 第一章 --all"));
    ASSERT_FALSE(has(reply, "检定 4 次"));
    for (const char* text : {".log stat --all", ".log stat 第一章 --all", ".log stat 第一章 ——all", ".log stat all"}) {
        f.run(text, &reply);
        ASSERT_TRUE(has(reply, "检定 4 次"));
        ASSERT_FALSE(has(reply, "成长检定"));   // 只给自己的角色列成长指令
    }
}

TEST(LogRollStats, GrowthListSkipsCharacteristics) {
    ASSERT_TRUE(log_roll_stats::canGrow("侦查"));
    for (const char* fixed : {"力量", "幸运", "理智", "信用评级", "克苏鲁神话"}) ASSERT_FALSE(log_roll_stats::canGrow(fixed));
}
