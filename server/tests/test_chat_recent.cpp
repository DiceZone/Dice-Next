// ─── Recent conversations + per-account chat window ───────────────────
// GET /api/chat/recent orders the client's "Active" list by each chat's
// newest message; the chat window shows only the selected bot account's
// lines, so two bots in one group do not show every message twice.

#include "test_framework.h"
#include "../src/service/chat_recent.h"
#include "../src/service/group_chat_buffer.h"

#include <string>

using namespace dice;

TEST(ChatRecent, SplitKeyKeepsColonsInScope) {
    std::string platform, scope;
    ASSERT_TRUE(chat_recent::splitKey("onebot_v11:private:10001", platform, scope));
    ASSERT_EQ(platform, std::string("onebot_v11"));
    ASSERT_EQ(scope, std::string("private:10001"));
    ASSERT_FALSE(chat_recent::splitKey("no-colon", platform, scope));
    ASSERT_FALSE(chat_recent::splitKey(":1001", platform, scope));
    ASSERT_FALSE(chat_recent::splitKey("qq:", platform, scope));
}

TEST(ChatRecent, KeepsNewestPerConversationNewestFirst) {
    chat_recent::Collector c;
    c.offer({"qq", "1001", "希亞", "u1", "開始跑團", false, false, 100, 1});
    c.offer({"qq", "1001", "骰娘", "bot", "好的", true, false, 200, 2});
    c.offer({"qq", "1001", "希亞", "u1", "舊訊息", false, false, 150, 3});
    c.offer({"qq", "private:u1", "希亞", "u1", ".r", false, false, 300, 4});
    c.offer({"discord", "1001", "x", "u2", "hi", false, false, 50, 5});

    const auto out = c.json(10);
    ASSERT_EQ(out.size(), size_t(3));
    ASSERT_EQ(out[0]["kind"].get<std::string>(), std::string("private"));
    ASSERT_EQ(out[0]["id"].get<std::string>(), std::string("u1"));
    ASSERT_EQ(out[1]["platform"].get<std::string>(), std::string("qq"));
    ASSERT_EQ(out[1]["kind"].get<std::string>(), std::string("group"));
    ASSERT_EQ(out[1]["preview"].get<std::string>(), std::string("好的"));
    ASSERT_TRUE(out[1]["self"].get<bool>());
    ASSERT_EQ(out[2]["platform"].get<std::string>(), std::string("discord"));

    ASSERT_EQ(c.json(1).size(), size_t(1));
}

TEST(ChatRecent, EqualTimesPreferLaterOrder) {
    chat_recent::Collector c;
    c.offer({"qq", "1001", "a", "u1", "first", false, false, 100, 7});
    c.offer({"qq", "1001", "b", "u2", "second", false, false, 100, 9});
    c.offer({"qq", "1001", "c", "u3", "stale", false, false, 100, 8});
    ASSERT_EQ(c.json(5)[0]["preview"].get<std::string>(), std::string("second"));
}

TEST(GroupChatLogAccounts, SameMessageFromTwoAccountsIsKeptPerAccount) {
    auto& log = GroupChatLog::instance();
    const std::string key = "test_chat_recent:2001";
    log.add(key, "希亞", "u1", "開始跑團", false, "m1", "botA");
    log.add(key, "希亞", "u1", "開始跑團", false, "m1", "botB");
    log.add(key, "希亞", "u1", "開始跑團", false, "m1", "botA");   // duplicate on A
    log.add(key, "骰娘A", "a", "收到", true, {}, "botA");

    ASSERT_EQ(log.recent(key, 100).size(), size_t(3));
    const auto a = log.recent(key, 100, "botA");
    ASSERT_EQ(a.size(), size_t(2));
    ASSERT_EQ(a[1]["content"].get<std::string>(), std::string("收到"));
    const auto b = log.recent(key, 100, "botB");
    ASSERT_EQ(b.size(), size_t(1));
    ASSERT_EQ(b[0]["content"].get<std::string>(), std::string("開始跑團"));
}

TEST(GroupChatLogAccounts, LinesWithoutAccountShowForEveryAccount) {
    auto& log = GroupChatLog::instance();
    const std::string key = "test_chat_recent:2002";
    log.add(key, "希亞", "u1", "舊資料", false);
    log.add(key, "希亞", "u1", "新資料", false, "m2", "botA");
    ASSERT_EQ(log.recent(key, 100, "botB").size(), size_t(1));
    ASSERT_EQ(log.recent(key, 100, "botA").size(), size_t(2));
    ASSERT_EQ(log.recent(key, 1, "botA")[0]["content"].get<std::string>(), std::string("新資料"));
}

TEST(GroupChatLogAccounts, SnapshotListsEveryLineWithAccount) {
    auto& log = GroupChatLog::instance();
    const std::string key = "test_chat_recent:2003";
    log.add(key, "希亞", "u1", "第一句", false, "m31", "botA");
    log.add(key, "希亞", "u1", "第二句", false, "m32", "botA");
    int lines = 0;
    for (const auto& line : log.snapshot()) {
        if (line.value("key", std::string()) != key) continue;
        ++lines;
        ASSERT_EQ(line["adapterId"].get<std::string>(), std::string("botA"));
    }
    ASSERT_EQ(lines, 2);
}

TEST(ChatRecent, AccountFilterKeepsOnlyThatAccountOnItsPlatform) {
    chat_recent::Collector c("botA", "qq");
    c.offer({"qq", "1001", "希亞", "u1", ".r", false, false, 100, 1, "botA", "m1"});
    c.offer({"qq", "1001", "希亞", "u1", ".r", false, false, 100, 2, "botB", "m1"});
    c.offer({"qq", "1001", "骰娘B", "b", "B 的回覆", true, false, 101, 3, "botB", ""});
    c.offer({"qq", "1002", "x", "u2", "舊資料", false, false, 90, 4, "", ""});
    c.offer({"discord", "9", "y", "u3", "hi", false, false, 80, 5, "botD", "d1"});
    const auto out = c.json(10);
    ASSERT_EQ(out.size(), size_t(3));
    ASSERT_EQ(out[0]["preview"].get<std::string>(), std::string(".r"));
    ASSERT_EQ(out[0]["times"].size(), size_t(1));
    ASSERT_EQ(out[2]["platform"].get<std::string>(), std::string("discord"));
}

TEST(ChatRecent, TimesCountIncomingOnceNewestFirst) {
    chat_recent::Collector c;
    c.offer({"qq", "1001", "希亞", "u1", "一", false, false, 100, 1, "botA", "m1"});
    c.offer({"qq", "1001", "希亞", "u1", "一", false, false, 100, 9, "botA", "m1"});   // window + chat.db
    c.offer({"qq", "1001", "希亞", "u1", "二", false, false, 105, 2, "botA", "m2"});
    c.offer({"qq", "1001", "希亞", "u1", "撤回", false, true, 106, 3, "botA", "m3"});
    c.offer({"qq", "1001", "骰娘", "b", "回覆", true, false, 107, 4, "botA", ""});
    const auto times = c.json(5)[0]["times"];
    ASSERT_EQ(times.size(), size_t(2));
    ASSERT_EQ(times[0].get<int64_t>(), int64_t(105));
    ASSERT_EQ(times[1].get<int64_t>(), int64_t(100));
}

TEST(ChatRecent, TimesAreCapped) {
    chat_recent::Collector c;
    for (int i = 0; i < 150; ++i)
        c.offer({"qq", "1001", "希亞", "u1", "x", false, false, 1000 + i, i, "botA", "m" + std::to_string(i)});
    ASSERT_EQ(c.json(5)[0]["times"].size(), chat_recent::Collector::kTimesCap);
}
