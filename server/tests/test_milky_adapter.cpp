#include "test_framework.h"
#include "../src/adapter/milky_adapter.h"

#include <memory>

using namespace dice;

TEST(MilkyAdapter, SingleMemberResponsesMustMatchTheRequestedPersonAndGroup) {
    const json member = {{"user_id", "30003"}, {"group_id", 20002}, {"card", "群名片"}, {"nickname", "昵称"}};
    json response = {{"status", "ok"}, {"retcode", 0}, {"data", member}};
    ASSERT_EQ(onebot_members::queriedName(response, "20002", "30003"), "群名片");
    ASSERT_TRUE(onebot_members::queriedName(response, "20002", "10001").empty());
    ASSERT_TRUE(onebot_members::queriedName(response, "20003", "30003").empty());
    response["data"] = {{"member", member}};
    response["data"]["member"]["card"] = "";
    ASSERT_EQ(onebot_members::queriedName(response, "20002", "30003"), "昵称");
    response["status"] = "failed";
    ASSERT_TRUE(onebot_members::queriedName(response, "20002", "30003").empty());
    ASSERT_TRUE(onebot_members::queriedName(nullptr, "20002", "30003").empty());
}

TEST(MilkyAdapter, ConvertsMediaMentionsRepliesAndFiles) {
    const json result = MilkyAdapter::buildOutgoingForTest(
        "before[CQ:image,file=https://example.test/image.png]"
        "[CQ:record,file=https://example.test/audio.ogg]"
        "[CQ:video,file=https://example.test/video.mp4,thumb=https://example.test/thumb.jpg]"
        "[CQ:at,qq=12345][CQ:at,qq=all][CQ:face,id=14][CQ:reply,id=99]"
        "[CQ:file,file=https://example.test/report.pdf,name=report.pdf]after");

    const json& segments = result.at("segments");
    ASSERT_EQ(segments.size(), static_cast<size_t>(9));
    ASSERT_EQ(segments[0]["data"]["text"].get<std::string>(), std::string("before"));
    ASSERT_EQ(segments[1]["type"].get<std::string>(), std::string("image"));
    ASSERT_EQ(segments[1]["data"]["uri"].get<std::string>(), std::string("https://example.test/image.png"));
    ASSERT_EQ(segments[2]["type"].get<std::string>(), std::string("record"));
    ASSERT_EQ(segments[3]["type"].get<std::string>(), std::string("video"));
    ASSERT_EQ(segments[3]["data"]["thumb_uri"].get<std::string>(), std::string("https://example.test/thumb.jpg"));
    ASSERT_EQ(segments[4]["data"]["user_id"].get<int64_t>(), int64_t{12345});
    ASSERT_EQ(segments[5]["type"].get<std::string>(), std::string("mention_all"));
    ASSERT_EQ(segments[6]["data"]["face_id"].get<std::string>(), std::string("14"));
    ASSERT_EQ(segments[7]["data"]["message_seq"].get<int64_t>(), int64_t{99});
    ASSERT_EQ(segments[8]["data"]["text"].get<std::string>(), std::string("after"));

    const json& files = result.at("files");
    ASSERT_EQ(files.size(), static_cast<size_t>(1));
    ASSERT_EQ(files[0]["name"].get<std::string>(), std::string("report.pdf"));
    ASSERT_EQ(files[0]["path"].get<std::string>(), std::string("https://example.test/report.pdf"));
}

TEST(MilkyAdapter, SkipsUnreadableLocalImagesInsteadOfFileUris) {
    const json deck = MilkyAdapter::buildSegmentsForTest(
        "[img,file=data/images/TAROT/a17.jpg]大吉");
    ASSERT_EQ(deck.size(), static_cast<size_t>(1));
    ASSERT_EQ(deck[0]["type"].get<std::string>(), std::string("text"));
    ASSERT_EQ(deck[0]["data"]["text"].get<std::string>(), std::string("大吉"));

    const json broken = MilkyAdapter::buildSegmentsForTest(
        "[CQ:image,file=/file:///C:/TAROT/a17.png]大吉");
    ASSERT_EQ(broken.size(), static_cast<size_t>(1));
    ASSERT_EQ(broken[0]["data"]["text"].get<std::string>(), std::string("大吉"));
}

TEST(MilkyAdapter, PreservesUnsupportedOrMalformedCqSegmentsAsText) {
    const json segments = MilkyAdapter::buildSegmentsForTest(
        "a[CQ:music,type=qq,id=1]b[CQ:at,qq=not-a-number]c[CQ:image]d");

    ASSERT_EQ(segments.size(), static_cast<size_t>(7));
    ASSERT_EQ(segments[0]["data"]["text"].get<std::string>(), std::string("a"));
    ASSERT_EQ(segments[1]["data"]["text"].get<std::string>(), std::string("[CQ:music,type=qq,id=1]"));
    ASSERT_EQ(segments[3]["data"]["text"].get<std::string>(), std::string("[CQ:at,qq=not-a-number]"));
    ASSERT_EQ(segments[5]["data"]["text"].get<std::string>(), std::string("[CQ:image]"));
    ASSERT_EQ(segments[6]["data"]["text"].get<std::string>(), std::string("d"));
}

TEST(MilkyAdapter, RejectsInvalidEventPayload) {
    auto adapter = std::make_shared<MilkyAdapter>("42");

    ASSERT_FALSE(adapter->handleEventPayload(json::object()));
    ASSERT_FALSE(adapter->handleEventPayload({{"event_type", "message_receive"}, {"data", json::array()}}));
}

TEST(MilkyAdapter, SupportsOnlyWebSocketEventTransport) {
    auto adapter = std::make_shared<MilkyAdapter>("42");

    ASSERT_FALSE(adapter->configure({
        {"endpoint", "http://127.0.0.1:8080"},
        {"connectionMode", "http"}
    }));
    ASSERT_EQ(adapter->lastError(), std::string("Milky currently supports WebSocket event transport only"));
    ASSERT_TRUE(adapter->configure({
        {"endpoint", "http://127.0.0.1:8080"},
        {"connectionMode", "forward_ws"},
        {"eventEndpoint", "ws://127.0.0.1:8080/event"}
    }));
}

TEST(MilkyAdapter, RoutesEventMessagesWithCqCompatibleContent) {
    auto adapter = std::make_shared<MilkyAdapter>("42");
    Message received;
    int callbacks = 0;
    adapter->onMessage([&](const Message& message) { received = message; ++callbacks; });

    ASSERT_TRUE(adapter->handleEventPayload({
        {"event_type", "message_receive"},
        {"self_id", 10001},
        {"time", 123456},
        {"data", {
            {"message_seq", 77}, {"message_scene", "group"}, {"peer_id", 20002},
            {"sender_id", 30003},
            {"group_member", {{"nickname", "平台昵称"}, {"card", "本群名片"}}},
            {"segments", json::array({
                {{"type", "text"}, {"data", {{"text", "hello "}}}},
                {{"type", "mention"}, {"data", {{"user_id", 10001}, {"name", "Dice"}}}},
                {{"type", "image"}, {"data", {{"temp_url", "https://example.test/image.png"}}}}
            })}
        }}
    }));

    ASSERT_EQ(callbacks, 1);
    ASSERT_EQ(received.platform, std::string("milky"));
    ASSERT_EQ(received.adapterId, std::string("42"));
    ASSERT_EQ(received.selfId, std::string("10001"));
    ASSERT_EQ(received.id, std::string("77"));
    ASSERT_EQ(received.targetId, std::string("20002"));
    ASSERT_EQ(received.senderId, std::string("30003"));
    ASSERT_EQ(received.content, std::string("hello "));
    ASSERT_EQ(received.rawContent,
              std::string("hello [CQ:at,qq=10001][CQ:image,file=https://example.test/image.png]"));
    ASSERT_EQ(received.atList.size(), static_cast<size_t>(1));
    ASSERT_EQ(received.atList.front(), std::string("10001"));
    ASSERT_EQ(received.extra.at("atNames").at("10001").get<std::string>(), "Dice");
    ASSERT_EQ(received.senderName, "平台昵称");
    ASSERT_EQ(adapter->getUserName("30003", "20002"), "本群名片");
    ASSERT_TRUE(adapter->getUserName("30003", "20003").empty());
    ASSERT_TRUE(adapter->getGroupMemberList("20002").empty());
    ASSERT_EQ(received.timestamp, int64_t{123456});
}

TEST(MilkyAdapter, MapsFriendNudgeAndGroupDisbandEvents) {
    auto adapter = std::make_shared<MilkyAdapter>("42");
    std::vector<BotEvent> events;
    adapter->onEvent([&](const BotEvent& event) { events.push_back(event); });

    ASSERT_TRUE(adapter->handleEventPayload({
        {"event_type", "friend_nudge"}, {"self_id", 10001},
        {"data", {{"user_id", 30003}, {"is_self_receive", true}}}
    }));
    ASSERT_TRUE(adapter->handleEventPayload({
        {"event_type", "group_disband"},
        {"data", {{"group_id", 20002}, {"operator_id", 30003}}}
    }));

    ASSERT_EQ(events.size(), static_cast<size_t>(2));
    ASSERT_EQ(static_cast<int>(events[0].type), static_cast<int>(EventType::kPoke));
    ASSERT_EQ(events[0].userId, std::string("10001"));
    ASSERT_EQ(events[0].operatorId, std::string("30003"));
    ASSERT_EQ(static_cast<int>(events[1].type), static_cast<int>(EventType::kGroupDecrease));
    ASSERT_EQ(events[1].groupId, std::string("20002"));
    ASSERT_EQ(events[1].userId, std::string("10001"));
    ASSERT_EQ(events[1].operatorId, std::string("30003"));
    ASSERT_EQ(events[1].subType, std::string("disband"));
}

TEST(MilkyAdapter, MemberRobotFlagSurvivesUntilTheMatchingDeparture) {
    auto adapter = std::make_shared<MilkyAdapter>("witness-test");
    adapter->onMessage([](const Message&) {});
    std::vector<BotEvent> events;
    adapter->onEvent([&](const BotEvent& event) { events.push_back(event); });
    auto kick = [&](int group) {
        return adapter->handleEventPayload({{"event_type", "group_member_decrease"}, {"self_id", 11},
            {"data", {{"group_id", group}, {"user_id", 22}, {"operator_id", 33}}}});
    };
    for (bool robot : {true, false}) {
        events.clear();
        ASSERT_TRUE(adapter->handleEventPayload({{"event_type", "message_receive"}, {"self_id", 11},
            {"data", {{"message_scene", "group"}, {"peer_id", 44}, {"sender_id", 22}, {"message_seq", robot ? 1 : 2},
                      {"group_member", {{"user_id", 22}, {"is_robot", robot}}},
                      {"segments", json::array({{{"type", "text"}, {"data", {{"text", "hello"}}}}})}}}}));
        ASSERT_TRUE(kick(45));
        ASSERT_TRUE(kick(44));
        ASSERT_EQ(events.size(), size_t(2));
        ASSERT_FALSE(events[0].memberIsRobot.has_value());
        ASSERT_TRUE(events[1].memberIsRobot == robot);
        ASSERT_EQ(events[1].userId, std::string("22"));
        ASSERT_EQ(events[1].operatorId, std::string("33"));
    }
}

TEST(MilkyAdapter, PreservesKickerAndDeliversMuteAndAdminEventsToNotificationLayer) {
    auto adapter = std::make_shared<MilkyAdapter>("notice-test");
    std::vector<BotEvent> events;
    adapter->onEvent([&](const BotEvent& event) { events.push_back(event); });
    for (const auto& data : std::vector<json>{
            {{"group_id", 12}, {"user_id", 34}, {"operator_id", 56}},
            {{"group_id", 12}, {"user_id", 34}}})
        ASSERT_TRUE(adapter->handleEventPayload({{"event_type", "group_member_decrease"}, {"self_id", 34}, {"data", data}}));
    ASSERT_TRUE(adapter->handleEventPayload({{"event_type", "group_mute"}, {"self_id", 34},
        {"data", {{"group_id", 12}, {"user_id", 34}, {"operator_id", 56}, {"duration", 3600}}}}));
    ASSERT_TRUE(adapter->handleEventPayload({{"event_type", "group_whole_mute"}, {"self_id", 34},
        {"data", {{"group_id", 12}, {"operator_id", 56}, {"is_mute", false}}}}));
    ASSERT_TRUE(adapter->handleEventPayload({{"event_type", "group_admin_change"}, {"self_id", 34},
        {"data", {{"group_id", 12}, {"user_id", 34}, {"is_set", true}}}}));
    ASSERT_EQ(events.size(), size_t(5));
    ASSERT_EQ(events[0].subType, std::string("kick")); ASSERT_EQ(events[0].operatorId, std::string("56"));
    ASSERT_EQ(events[1].subType, std::string("leave"));
    ASSERT_EQ(events[2].subType, std::string("ban")); ASSERT_TRUE(events[2].type == EventType::kGroupBan);
    ASSERT_EQ(events[3].subType, std::string("whole_lift_ban"));
    ASSERT_TRUE(events[4].type == EventType::kGroupAdmin); ASSERT_EQ(events[4].subType, std::string("set"));
}

TEST(MilkyAdapter, RoutesTemporaryMessagesAsPrivate) {
    auto adapter = std::make_shared<MilkyAdapter>("42");
    Message received;
    adapter->onMessage([&](const Message& message) { received = message; });

    ASSERT_TRUE(adapter->handleEventPayload({
        {"event_type", "message_receive"},
        {"data", {{"message_scene", "temp"}, {"peer_id", 30003}, {"sender_id", 30003},
                   {"group", {{"group_id", 20002}, {"group_name", "source group"}}},
                   {"segments", json::array({{{"type", "text"}, {"data", {{"text", "hi"}}}}})}}}
    }));
    ASSERT_EQ(static_cast<int>(received.type), static_cast<int>(MessageType::kPrivate));
    ASSERT_EQ(received.targetId, std::string("30003"));
    ASSERT_EQ(received.extra["sourceGroupId"].get<std::string>(), std::string("20002"));
    ASSERT_EQ(received.extra["sourceGroupName"].get<std::string>(), std::string("source group"));
}

TEST(MilkyAdapter, MapsFriendRecallAndEssenceEvents) {
    auto adapter = std::make_shared<MilkyAdapter>("42");
    std::vector<BotEvent> events;
    adapter->onEvent([&](const BotEvent& event) { events.push_back(event); });

    ASSERT_TRUE(adapter->handleEventPayload({
        {"event_type", "message_recall"}, {"self_id", 10001},
        {"data", {{"message_scene", "friend"}, {"peer_id", 30003}, {"sender_id", 30003},
                   {"operator_id", 30003}, {"message_seq", 88}}}
    }));
    ASSERT_TRUE(adapter->handleEventPayload({
        {"event_type", "group_essence_message_change"}, {"self_id", 10001},
        {"data", {{"group_id", 20002}, {"message_seq", 77}, {"is_set", true}}}
    }));

    ASSERT_EQ(events.size(), static_cast<size_t>(2));
    ASSERT_TRUE(events[0].type == EventType::kFriendRecall);
    ASSERT_EQ(events[0].userId, std::string("30003"));
    ASSERT_EQ(events[0].extra["message_id"].get<std::string>(), std::string("88"));
    ASSERT_TRUE(events[1].type == EventType::kEssence);
    ASSERT_EQ(events[1].groupId, std::string("20002"));
    ASSERT_EQ(events[1].subType, std::string("add"));
    ASSERT_EQ(events[1].extra["message_id"].get<std::string>(), std::string("77"));
}

TEST(MilkyAdapter, ClampsHistoryRequestsToProtocolLimit) {
    ASSERT_EQ(MilkyAdapter::historyLimitForTest(50), 30);
    ASSERT_EQ(MilkyAdapter::historyLimitForTest(0), 20);
    ASSERT_EQ(MilkyAdapter::historyLimitForTest(-1), 20);
}

TEST(MilkyAdapter, NormalizesGroupFileRequestsAndResponses) {
    const json request = MilkyAdapter::buildApiRequestForTest(
        "get_group_file_url", {{"group_id", 20002}, {"file_id", "file-1"}, {"busid", 0}});
    ASSERT_EQ(request["path"].get<std::string>(), std::string("/api/get_group_file_download_url"));
    ASSERT_FALSE(request["body"].contains("busid"));

    json response = MilkyAdapter::normalizeActionResponseForTest("get_group_root_files", {
        {"status", "ok"}, {"retcode", 0},
        {"data", {
            {"files", json::array({{{"file_id", "file-1"}, {"uploaded_time", 123},
                                     {"uploader_id", 30003}, {"downloaded_times", 4}}})},
            {"folders", json::array({{{"folder_id", "folder-1"}, {"file_count", 5}}})}
        }}
    });
    ASSERT_EQ(response["data"]["files"][0]["upload_time"].get<int>(), 123);
    ASSERT_EQ(response["data"]["files"][0]["uploader"].get<int>(), 30003);
    ASSERT_EQ(response["data"]["files"][0]["download_times"].get<int>(), 4);
    ASSERT_EQ(response["data"]["folders"][0]["total_file_count"].get<int>(), 5);

    response = MilkyAdapter::normalizeActionResponseForTest("get_group_file_url", {
        {"status", "ok"}, {"retcode", 0}, {"data", {{"download_url", "https://example.test/file"}}}
    });
    ASSERT_EQ(response["data"]["url"].get<std::string>(), std::string("https://example.test/file"));
}
