#include "test_framework.h"
#include "adapter/adapter_manager.h"

#include <chrono>
#include <filesystem>

using namespace dice;

namespace {

BotEvent friendRequest(const std::string& user = "180698269", const std::string& comment = "我是来自群聊的温常安") {
    BotEvent ev;
    ev.type = EventType::kFriendRequest;
    ev.platform = "onebot_v11";
    ev.adapterId = "1";
    ev.userId = user;
    ev.comment = comment;
    return ev;
}

struct DedupeTestDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("dicenext-request-dedupe-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    DedupeTestDir() {
        if (!std::filesystem::create_directory(path)) throw std::runtime_error("cannot create test directory");
    }
    ~DedupeTestDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

}  // namespace

// 2026-12-06 NapCat 在 110 毫秒内把同一个好友申请推了三次：只能同意一次、通知一次。
TEST(RequestEventDedupe, RepeatedPushOfTheSameRequestIsHandledOnce) {
    DedupeTestDir dir;
    Database db;
    ASSERT_TRUE(db.open((dir.path / "test.db").string()));
    AdapterManager manager(db);
    int handled = 0;
    manager.onEvent([&](const BotEvent&) { ++handled; });
    auto first = friendRequest();
    first.flag = "flag-1";
    auto second = friendRequest();
    second.flag = "flag-2";   // 重推时 flag 是否相同无法确认，不能靠它
    manager.routeEvent(first);
    manager.routeEvent(second);
    manager.routeEvent(first);
    ASSERT_EQ(handled, 1);
}

TEST(RequestEventDedupe, DifferentRequestsAndOtherEventsStillPass) {
    RequestEventDedupe dedupe;
    const auto now = RequestEventDedupe::Clock::now();
    ASSERT_TRUE(dedupe.firstSeen(friendRequest(), now));
    ASSERT_TRUE(dedupe.firstSeen(friendRequest("10001"), now));
    ASSERT_TRUE(dedupe.firstSeen(friendRequest("180698269", "另一段验证信息"), now));

    auto group = friendRequest();
    group.type = EventType::kGroupRequest;
    group.subType = "add";
    group.groupId = "1135136212";
    ASSERT_TRUE(dedupe.firstSeen(group, now));
    auto otherGroup = group;
    otherGroup.groupId = "1135136213";
    ASSERT_TRUE(dedupe.firstSeen(otherGroup, now));
    ASSERT_FALSE(dedupe.firstSeen(group, now));

    auto otherAdapter = friendRequest();
    otherAdapter.adapterId = "2";
    ASSERT_TRUE(dedupe.firstSeen(otherAdapter, now));

    BotEvent poke;
    poke.type = EventType::kPoke;
    poke.adapterId = "1";
    poke.userId = "180698269";
    ASSERT_TRUE(dedupe.firstSeen(poke, now));
    ASSERT_TRUE(dedupe.firstSeen(poke, now));
}

TEST(RequestEventDedupe, SameRequestAfterTheWindowIsHandledAgain) {
    RequestEventDedupe dedupe;
    const auto now = RequestEventDedupe::Clock::now();
    ASSERT_TRUE(dedupe.firstSeen(friendRequest(), now));
    ASSERT_FALSE(dedupe.firstSeen(friendRequest(), now + std::chrono::seconds(59)));
    ASSERT_TRUE(dedupe.firstSeen(friendRequest(), now + RequestEventDedupe::kWindow));
}
