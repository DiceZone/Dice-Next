// 聊天记录默认不写 chat.db；模拟聊天窗口改用内存缓冲。

#include "test_framework.h"
#include "../src/service/ai_chat_history.h"
#include "../src/service/chat_persistence.h"
#include "../src/service/group_chat_buffer.h"

#include <chrono>
#include <filesystem>

using namespace dice;
using json = nlohmann::json;
namespace fs = std::filesystem;

namespace {

struct TempConfig {
    fs::path root;
    std::unique_ptr<ConfigManager> cfg;
    TempConfig() {
        root = fs::temp_directory_path() / ("dnx-chat-persist-" + std::to_string(
            std::chrono::steady_clock::now().time_since_epoch().count()));
        cfg = std::make_unique<ConfigManager>(root.string());
        cfg->load();
    }
    ~TempConfig() { cfg.reset(); std::error_code ec; fs::remove_all(root, ec); }
};

struct FakeRouter {
    bool groupAi = true;
    bool whitelisted = true;
    bool aiEnabledForGroup(const std::string&, const std::string&, const std::string& = {}) const { return groupAi; }
    bool aiWhitelistOk(const std::string&, const std::string&, bool) const { return whitelisted; }
};

std::string firstMsgIds(const json& lines) {
    std::string out;
    for (const auto& line : lines) out += line.value("msgId", std::string()) + ",";
    return out;
}

} // namespace

TEST(ChatPersistence, OffByDefaultAndScopedOverridesApply) {
    TempConfig t;
    FakeRouter router;
    ASSERT_FALSE(chat_persistence::enabledFor(*t.cfg, router, "onebot_v11", "napcat", "1001"));
    t.cfg->set<json>("dice/scoped_overrides", json{{"account", {{"napcat", {{"dice", {{"chat_persist", true}}}}}}}});
    ASSERT_TRUE(chat_persistence::enabledFor(*t.cfg, router, "onebot_v11", "napcat", "1001"));
    ASSERT_FALSE(chat_persistence::enabledFor(*t.cfg, router, "onebot_v11", "other", "1001"));
    t.cfg->set<bool>("dice/chat_persist", true);
    ASSERT_TRUE(chat_persistence::enabledFor(*t.cfg, router, "onebot_v11", "other", "1001"));
}

TEST(ChatPersistence, GroupsUsingAiKeepHistory) {
    TempConfig t;
    FakeRouter router;
    t.cfg->set<json>("dice/ai", json{{"enabled", true}, {"chat", {{"enabled", true}}}});
    ASSERT_TRUE(chat_persistence::enabledFor(*t.cfg, router, "onebot_v11", "napcat", "1001"));
    ASSERT_FALSE(chat_persistence::enabledFor(*t.cfg, router, "onebot_v11", "napcat", "private:10001"));
    router.groupAi = false;
    ASSERT_FALSE(chat_persistence::enabledFor(*t.cfg, router, "onebot_v11", "napcat", "1001"));
    router.groupAi = true; router.whitelisted = false;
    ASSERT_FALSE(chat_persistence::enabledFor(*t.cfg, router, "onebot_v11", "napcat", "1001"));
}

TEST(GroupChatBuffer, HistoryIsOrderedDeduplicatedAndRecallable) {
    auto& log = GroupChatLog::instance();
    const std::string key = "test:chat-buffer-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    log.addHistory(key, "希亚", "10001", "first", false, "m1", 100);
    log.addHistory(key, "希亚", "10001", "third", false, "m3", 300);
    log.addHistory(key, "希亚", "10001", "second", false, "m2", 200);
    log.addHistory(key, "希亚", "10001", "second again", false, "m2", 200);
    auto lines = log.recent(key, 10);
    ASSERT_EQ(lines.size(), size_t(3));
    ASSERT_EQ(firstMsgIds(lines), std::string("m1,m2,m3,"));
    log.add(key, "希亚", "10001", "live", false, "m4");
    log.markRecalled(key, "m2");
    lines = log.recent(key, 10);
    ASSERT_EQ(firstMsgIds(lines), std::string("m1,m2,m3,m4,"));
    ASSERT_TRUE(lines[1].value("recalled", false));
    ASSERT_FALSE(lines[0].value("recalled", true));
}

TEST(AiConversation, HistoryIncludesTheLatestOwnReplyAndResolvesQuotes) {
    TempConfig config;
    Database db;
    ASSERT_TRUE(db.open((config.root / "test.db").string()));
    auto* store = db.getChatStorage();
    ASSERT_TRUE(store != nullptr);
    int64_t clock = 1000;
    auto add = [&](std::string id, std::string who, std::string text, int self = 0, std::string group = "group",
                   std::string account = "bot", int recalled = 0) {
        ChatMsgRow row;
        row.platform = "qq"; row.adapterId = account; row.groupId = group; row.msgId = id; row.userId = "id-" + who;
        row.sender = who; row.content = text; row.self = self; row.recalled = recalled; row.time = ++clock;
        return store->insert(row);
    };
    const auto command = [](const std::string& text) { return text.rfind(".", 0) == 0; };
    auto ask = [&](const std::string& id, const std::string& who, const std::string& quote) {
        Message m; m.platform = "qq"; m.adapterId = "bot"; m.targetId = "group"; m.selfId = "id-骰娘";
        m.id = id; m.senderId = "id-" + who; m.senderName = who;
        if (!quote.empty()) m.extra["quoted_message_id"] = quote;
        return m;
    };
    auto turn = [](const std::string& who, const std::string& text) {
        aichat::HistoryLine l{who, text}; l.turn = 1; return l;
    };
    add("old", "甲", "钥匙在井里");
    add("removed", "甲", "撤回了", 0, "group", "bot", 1);
    add("elsewhere", "甲", "别的群", 0, "other");
    add("other-bot", "甲", "别的账号", 0, "group", "other");
    add("roll", "甲", "[CQ:at,qq=id-骰娘] .ra 侦查");
    add("result", "骰娘", "D100=35/60 成功", 1);
    const auto before = add("q", "甲", "今晚跑什么？");
    add("anchor", "乙", "[CQ:reply,id=q]有推荐吗[CQ:at,qq=id-甲]");
    add("own", "骰娘", "推荐《追书人》", 1);          // 收到发言之后才发出的回复
    add("later", "丙", "[CQ:reply,id=own]短一点的吧");

    auto lines = aichat::loadTurnHistory(*config.cfg, store, {ask("anchor", "乙", "q")},
        {turn("乙", "有推荐吗[CQ:at,qq=id-甲]")}, 30, before, command);
    ASSERT_EQ(lines.size(), size_t(7));
    ASSERT_EQ(lines[1].text, std::string("@你 .ra 侦查"));
    ASSERT_TRUE(lines[2].self && lines[2].command);
    ASSERT_EQ(lines[4].turn, size_t(1));                       // 留在原来的位置，且不会出现两次
    ASSERT_EQ(lines[4].text, std::string("有推荐吗@甲 "));
    ASSERT_EQ(lines[4].cite, std::string("甲：今晚跑什么？"));
    ASSERT_TRUE(lines[5].self && !lines[5].command);
    ASSERT_EQ(lines[5].text, std::string("推荐《追书人》"));
    ASSERT_EQ(lines[6].cite, std::string("你：推荐《追书人》"));

    // 超出近期范围的引用单独查找；看不到的消息只说明看不到。
    auto quoting = [&](const std::string& id, int limit = 1) {
        return aichat::loadTurnHistory(*config.cfg, store, {ask("new", "乙", id)}, {turn("乙", "呢？")}, limit, before, command).back();
    };
    ASSERT_EQ(quoting("old").cite, std::string("甲：钥匙在井里"));
    for (const auto* id : {"removed", "elsewhere", "other-bot"}) ASSERT_TRUE(quoting(id).citeMissing);
    ASSERT_TRUE(quoting("old", 0).citeMissing);

    // 平台没有消息编号时，按发言人认出已经入库的同一条发言。
    const auto mark = add("x", "丙", "先等等");
    add("", "乙", "那我呢");
    lines = aichat::loadTurnHistory(*config.cfg, store, {ask("", "乙", "")}, {turn("乙", "那我呢")}, 30, mark, command);
    ASSERT_EQ(std::count_if(lines.begin(), lines.end(), [](const auto& l) { return l.text == "那我呢"; }), 1);
    ASSERT_EQ(lines.back().turn, size_t(1));
}

TEST(AiConversation, SameNameSpeakersAreToldApart) {
    TempConfig config;
    Database db;
    ASSERT_TRUE(db.open((config.root / "test.db").string()));
    auto* store = db.getChatStorage();
    for (const std::string id : {"10001", "10002"}) {
        ChatMsgRow row; row.platform = "qq"; row.adapterId = "bot"; row.groupId = "group"; row.msgId = id;
        row.userId = id; row.sender = "希亚"; row.content = "我是" + id; store->insert(row);
    }
    Message m; m.platform = "qq"; m.adapterId = "bot"; m.targetId = "group"; m.id = "10002"; m.senderId = "10002";
    aichat::HistoryLine current{"希亚", "我是10002"}; current.turn = 1;
    const auto lines = aichat::loadTurnHistory(*config.cfg, store, {m}, {current}, 10, 0, [](const std::string&) { return false; });
    ASSERT_EQ(lines.size(), size_t(2));
    ASSERT_EQ(lines[0].sender, std::string("希亚#0001"));
    ASSERT_EQ(lines[1].sender, std::string("希亚#0002"));
}

TEST(GroupChatBuffer, RecognisesTheAccountsOwnMessages) {
    auto& log = GroupChatLog::instance();
    log.add("test:own", "骰娘", "9", "在", true, "m1", "bot");
    log.add("test:own", "希亚", "1", "在吗", false, "m2", "bot");
    ASSERT_TRUE(log.isOwn("test:own", "m1", "bot"));
    ASSERT_FALSE(log.isOwn("test:own", "m2", "bot"));
    ASSERT_FALSE(log.isOwn("test:own", "m1", "other"));
    ASSERT_FALSE(log.isOwn("test:none", "m1", "bot"));
}

TEST(AiConversation, CorrectedCluesEventsAndReviewedTermsStayDistinct) {
    TempConfig config;
    Database db;
    ASSERT_TRUE(db.open((config.root / "test.db").string()));
    auto* store = db.getChatStorage();
    std::vector<ChatMsgRow> lines;
    for (auto text : {"钥匙在井里","上次讲错了，在井旁的石缝","我拿走钥匙了","我猜钥匙被换过","我们群叫守秘人锅盖"}) {
        ChatMsgRow r; r.platform="qq"; r.groupId="A"; r.userId="host"; r.sender="主持人"; r.content=text;
        r.id=store->insert(r); lines.push_back(r);
    }
    const auto items = json::array({
        {{"type","fact"},{"source",lines[0].id},{"text","钥匙在井里"}},
        {{"type","correction"},{"source",lines[1].id},{"before","钥匙在井里"},{"text","钥匙在井旁的石缝"}},
        {{"type","event"},{"source",lines[2].id},{"text","调查员拿走了钥匙"}},
        {{"type","guess"},{"source",lines[3].id},{"text","钥匙被换过"}},
        {{"type","alias"},{"source",lines[4].id},{"term","锅盖"},{"text","守秘人"}}
    });
    auto findings = aimemory::parseFindings(items,lines);
    ASSERT_EQ(findings.size(),size_t(4));
    int checks=0;
    auto embed = [](const std::vector<std::string>& input) {
        ai::EmbedResult r; r.ok = true; r.vectors.assign(input.size(), {1.f,0.f}); return r;
    };
    auto verify = [&](const ChatMsgRow& source,const AiMemoryRow& old,const aimemory::Finding& f) -> std::optional<bool> {
        ++checks; return source.id==lines[1].id && old.content==f.before && f.type=="correction";
    };
    ASSERT_TRUE(aimemory::writeFindings(*config.cfg,store,"group","qq:A",findings,embed,verify));
    ASSERT_EQ(checks,1);
    ASSERT_TRUE(aimemory::writeFindings(*config.cfg,store,"group","qq:A",findings,embed,verify));
    auto rows = store->get_all<AiMemoryRow>(sqlite_orm::order_by(&AiMemoryRow::id));
    ASSERT_EQ(rows.size(),size_t(3));
    ASSERT_EQ(rows[0].content,std::string("钥匙在井旁的石缝"));
    ASSERT_EQ(rows[0].refId,lines[1].id);
    ASSERT_EQ(aimemory::metadata(rows[0]).at("previous")[0].at("text").get<std::string>(),std::string("钥匙在井里"));
    ASSERT_EQ(aimemory::metadata(rows[1]).at("type").get<std::string>(),std::string("event"));
    ASSERT_TRUE(aimemory::glossary(store,"qq:A","锅盖在吗").empty());
    auto m=aimemory::metadata(rows[2]); m["approved"]=true; rows[2].metadata=m.dump(); store->update(rows[2]);
    ASSERT_TRUE(aimemory::glossary(store,"qq:A","锅盖在吗").find("守秘人")!=std::string::npos);
    ASSERT_TRUE(aimemory::glossary(store,"qq:B","锅盖在吗").empty());
}

TEST(AiConversation, TargetAndRecallAreValidatedIndependently) {
    auto targeted=aichat::parseFocus(R"({"target":2,"memory_query":"  钥匙原来的位置  "})",2);
    ASSERT_EQ(targeted.target,size_t(2));
    ASSERT_EQ(targeted.recall.value(),std::string("钥匙原来的位置"));
    auto room=aichat::parseFocus(R"({"target":0,"memory_query":" "})",2);
    ASSERT_EQ(room.target,size_t(0));
    ASSERT_TRUE(room.recall.value().empty());
    ASSERT_EQ(aichat::parseFocus(R"({"target":200})",2).target,size_t(1));
    ASSERT_FALSE(aichat::parseFocus("invalid",2).recall.has_value());
}

TEST(AiConversation, OpensPreReviewMemoryDatabaseWithoutLosingStoredFacts) {
    TempConfig config;
    Database db;
    const auto path = (config.root / "test.db").string();
    ASSERT_TRUE(db.open(path));
    AiMemoryRow old; old.kind="fact"; old.scope="group"; old.scopeId="qq:A";
    old.content="旧版保存的线索"; old.embedding="[1,0]"; old.hits=7;
    auto id=db.getChatStorage()->insert(old);
    db.close();
    sqlite3* raw=nullptr;
    ASSERT_EQ(sqlite3_open((config.root / "chat.db").string().c_str(), &raw), SQLITE_OK);
    auto rc=sqlite3_exec(raw,"ALTER TABLE ai_memory DROP COLUMN metadata",nullptr,nullptr,nullptr);
    sqlite3_close(raw);
    ASSERT_EQ(rc,SQLITE_OK);
    ASSERT_TRUE(db.open(path));
    auto saved=db.getChatStorage()->get<AiMemoryRow>(id);
    ASSERT_EQ(saved.content,old.content);
    ASSERT_EQ(saved.hits,7);
    ASSERT_EQ(saved.embedding,old.embedding);
    ASSERT_TRUE(aimemory::metadata(saved).empty());
}
