#include "test_framework.h"
#include "../src/adapter/qq_official_adapter.h"
#include <memory>
#include <set>

using namespace dice;
namespace {
struct OfficialProtocolFixture {
    std::shared_ptr<QQOfficialAdapter> adapter = std::make_shared<QQOfficialAdapter>("protocol");
    struct Request { drogon::HttpMethod method; std::string path; json body; };
    std::vector<Request> requests;
    std::vector<Message> messages;
    std::vector<BotEvent> events;
    json response = json::object(), result;
    OfficialProtocolFixture() {
        adapter->configure({{"appId", "app"}, {"appSecret", "fixture-only"}});
        adapter->setApiTransportForTest([this](auto method, const auto& path, const auto& body, auto cb) {
            requests.push_back({method, path, body}); cb(QQOfficialAdapter::apiResponseForTest(200, response));
        });
        adapter->onMessage([this](const auto& message) { messages.push_back(message); });
        adapter->onEvent([this](const auto& event) { events.push_back(event); });
    }
    void call(const std::string& action, const json& params) {
        result = nullptr; adapter->invokeActionAsync(action, params, [this](json reply) { result = std::move(reply); });
    }
};
}

TEST(OfficialProtocol, IntegerFieldsAcceptNumericStrings) {
    ASSERT_EQ(qqprotocol::integer({{"total", 3}}, "total", -1), 3);
    ASSERT_EQ(qqprotocol::integer({{"total", "3"}}, "total", -1), 3);
    ASSERT_EQ(qqprotocol::integer({{"total", "x"}}, "total", -1), -1);
    ASSERT_EQ(qqprotocol::asInteger(json("45000")).value_or(0), int64_t(45000));
    ASSERT_FALSE(qqprotocol::asInteger(json("bad")).has_value());
}

TEST(OfficialProtocol, TimestampAcceptsUnixAndRFC3339OffsetsAndRejectsBrokenDates) {
    const auto utc = qqprotocol::timestamp("2026-10-09T10:37:20Z", -1);
    ASSERT_TRUE(utc > 0);
    ASSERT_EQ(qqprotocol::timestamp("2026-10-09T18:37:20+08:00", -1), utc);
    ASSERT_EQ(qqprotocol::timestamp("2026-10-09T04:07:20-06:30", -1), utc);
    ASSERT_EQ(qqprotocol::timestamp("2026-10-09T18:37:20.123+08:00", -1), utc);
    ASSERT_EQ(qqprotocol::timestamp(utc, -1), utc);
    for (const auto& input : {json(nullptr), json::object(), json("invalid"), json("2026-02-30T10:00:00Z"),
            json("2026-10-09T18:37:20+99:00"), json("2026-10-09T25:00:00Z"), json(-1)})
        ASSERT_EQ(qqprotocol::timestamp(input, 123), int64_t(123));
}

TEST(OfficialProtocol, SharesUseCurrentDataUrlAndKeepSafeLegacyFallbacks) {
    ASSERT_EQ(qqprotocol::shareUrl({{"data", {{"url", "https://qun.qq.com/robot?robot_uin=123"}}}}), "https://qun.qq.com/robot?robot_uin=123");
    ASSERT_EQ(qqprotocol::shareUrl({{"url_link", "https://qun.qq.com/legacy"}}), "https://qun.qq.com/legacy");
    ASSERT_TRUE(qqprotocol::shareUrl({{"data", {{"url", "javascript:alert(1)"}}}}).empty());
    ASSERT_TRUE(qqprotocol::shareUrl({{"data", nullptr}}).empty());
}

TEST(OfficialProtocol, NewMemberIntentsAreOptInAndLeaveExistingSubscriptionsIntact) {
    OfficialProtocolFixture f;
    const int original = (1 << 25) | (1 << 26) | (1 << 30);
    ASSERT_EQ(f.adapter->gatewayIntentsForTest(), original);
    f.adapter->configure({{"appId", "app"}, {"appSecret", "fixture"}, {"subscribeGroupMemberEvents", true}});
    ASSERT_EQ(f.adapter->gatewayIntentsForTest(), original | (1 << 24));
    ASSERT_TRUE(f.adapter->capabilities().value("group_member_events_enabled", false));
}

TEST(OfficialProtocol, AllAdvertisedApiActionsHaveADocumentedWireRoute) {
    struct Route { std::string action, path; drogon::HttpMethod method; };
    const std::vector<Route> routes = {
        {"qq_get_mute", "/v2/groups/g/restrict_chat_setting", drogon::Get}, {"qq_set_mute", "/v2/groups/g/restrict_chat_setting", drogon::Post},
        {"qq_join_requests", "/v2/groups/g/join_request_list", drogon::Get}, {"qq_approve_join", "/v2/groups/g/approval_join_request/u", drogon::Post},
        {"qq_list_join_strategies", "/v2/groups/join_approval_strategy", drogon::Get}, {"qq_create_join_strategy", "/v2/groups/join_approval_strategy", drogon::Post},
        {"qq_update_join_strategy", "/v2/groups/join_approval_strategy/s", drogon::Patch}, {"qq_delete_join_strategy", "/v2/groups/join_approval_strategy/s", drogon::Delete},
        {"qq_execute_join_strategy", "/v2/groups/join_approval_strategy/s/execute", drogon::Post}, {"qq_update_join_whitelist", "/v2/groups/join_approval_strategy/s/whitelist_users", drogon::Post},
        {"qq_group_announces", "/v2/groups/g/announces", drogon::Get},
        {"qq_group_info", "/v2/groups/g/info", drogon::Get}, {"qq_bot_state", "/v2/groups/g/bot_state", drogon::Get},
        {"qq_group_members", "/v2/groups/g/members", drogon::Get}, {"qq_group_member", "/v2/groups/g/members/u", drogon::Get},
        {"qq_blacklist", "/v2/groups/g/member_blacklist", drogon::Get}, {"qq_set_blacklist", "/v2/groups/g/member_blacklist", drogon::Post},
        {"qq_remove_members", "/v2/groups/g/batch_remove_members", drogon::Post}, {"qq_recall", "/v2/groups/g/messages/m", drogon::Delete},
        {"qq_stream_message", "/v2/users/u/stream_messages", drogon::Post}, {"qq_get_menu", "/v2/menu", drogon::Get}, {"qq_set_menu", "/v2/menu", drogon::Put},
        {"qq_list_panels", "/v2/panels", drogon::Get}, {"qq_create_panel", "/v2/panels", drogon::Post}, {"qq_get_panel", "/v2/panels/p", drogon::Get},
        {"qq_update_panel", "/v2/panels/p", drogon::Put}, {"qq_delete_panel", "/v2/panels/p", drogon::Delete}, {"qq_panel_target", "/v2/panels/p/target", drogon::Put},
        {"qq_me", "/users/@me", drogon::Get}, {"qq_user_info", "/v2/users/u/info", drogon::Get}, {"qq_my_guilds", "/users/@me/guilds", drogon::Get}, {"qq_guild", "/guilds/guild", drogon::Get},
        {"qq_guild_channels", "/guilds/guild/channels", drogon::Get}, {"qq_create_channel", "/guilds/guild/channels", drogon::Post},
        {"qq_channel", "/channels/channel", drogon::Get}, {"qq_update_channel", "/channels/channel", drogon::Patch}, {"qq_delete_channel", "/channels/channel", drogon::Delete},
        {"qq_interaction", "/interactions/i", drogon::Put}, {"qq_generate_share_url", "/v2/generate_url_link", drogon::Post},
        {"qq_send_message", "/v2/groups/g/messages", drogon::Post}, {"qq_input_notify", "/v2/users/u/messages", drogon::Post},
        {"qq_wakeup_message", "/v2/users/u/messages", drogon::Post}, {"qq_media_files", "/v2/groups/g/files", drogon::Post},
        {"qq_upload_prepare", "/v2/groups/g/upload_prepare", drogon::Post}, {"qq_upload_part_finish", "/v2/groups/g/upload_part_finish", drogon::Post},
        {"qq_gateway", "/gateway", drogon::Get},
        {"qq_material_prepare", "/v2/media-images/prepare", drogon::Post},
        {"qq_material_complete", "/v2/media-images/complete", drogon::Post},
        {"qq_material_list", "/v2/media-images", drogon::Get},
        {"qq_material_delete", "/v2/media-images/image/delete", drogon::Delete}
    };
    std::set<std::string> tested;
    for (const auto& route : routes) {
        OfficialProtocolFixture f;
        json params = {{"groupId", "g"}, {"userOpenId", "u"}, {"memberOpenId", "u"}, {"strategyId", "s"}, {"panelId", "p"},
            {"messageId", "m"}, {"guildId", "guild"}, {"channelId", "channel"}, {"interactionId", "i"}, {"memberOpenIds", json::array({"u"})},
            {"userOpenIds", json::array({"u"})}, {"whitelistUsers", json::array({"12345"})},
            {"members", json::array({{{"op", "add"}, {"member_openid", "u"}, {"mute_expire_at", "2026-10-30T10:00:00+08:00"}}})},
            {"body", {{"content", "fixture-only"}, {"code", 0}}}};
        if (route.action == "qq_input_notify" || route.action == "qq_wakeup_message" || route.action == "qq_stream_message") params.erase("groupId");
        if (route.action == "qq_material_prepare" || route.action == "qq_material_complete")
            params["body"] = {{"file_name", "demo.png"}, {"file_size", 4}, {"content_type", "image/png"},
                {"md5", std::string(32, 'a')}, {"sha1", std::string(40, 'b')}, {"upload_id", "upload"}};
        params["imageId"] = "image";
        f.call(route.action, params);
        ASSERT_TRUE(f.result.is_object() && f.result.value("ok", false));
        ASSERT_EQ(f.requests.size(), size_t(1)); ASSERT_EQ(f.requests[0].path, route.path); ASSERT_EQ(f.requests[0].method, route.method);
        tested.insert(route.action);
    }
    // The upload orchestration spans prepare/PUT/complete and has its own wire test below.
    tested.insert("qq_material_upload");
    tested.insert("qq_material_pin");
    const auto advertised = qqprotocol::actions(); ASSERT_EQ(tested.size(), advertised.size());
    for (const auto& action : advertised) ASSERT_TRUE(tested.count(action.get<std::string>()));
}

TEST(OfficialProtocol, MaterialsValidateMetadataAndPreserveAccountScopedReferences) {
    OfficialProtocolFixture f;
    json metadata = {{"file_name", "demo.png"}, {"file_size", 1024}, {"content_type", "image/png"},
        {"md5", std::string(32, 'a')}, {"sha1", std::string(40, 'b')}};
    for (const auto& [field, value] : std::vector<std::pair<std::string, json>>{
            {"file_size", 0}, {"file_size", 10485761}, {"file_size", "1024"},
            {"file_name", "../demo.png"}, {"content_type", "image/jpeg"}, {"md5", "bad"}, {"sha1", nullptr}}) {
        auto bad = metadata; bad[field] = value;
        f.call("qq_material_prepare", {{"body", bad}});
        ASSERT_FALSE(f.result.value("ok", true));
    }
    f.call("qq_material_complete", {{"body", {{"md5", std::string(32, 'a')}}}});
    ASSERT_FALSE(f.result.value("ok", true));
    f.call("qq_material_delete", {{"imageId", ""}});
    ASSERT_FALSE(f.result.value("ok", true));
    ASSERT_TRUE(f.requests.empty());
    f.response = {{"images", json::array()}, {"next_cursor", "next"}, {"total", 0}};
    f.call("qq_material_list", {{"cursor", "page2"}});
    ASSERT_EQ(f.requests.back().body["cursor"].get<std::string>(), "page2");
    ASSERT_EQ(f.result["data"]["next_cursor"].get<std::string>(), "next");
    f.call("qq_material_delete", {{"imageId", "a/b?x"}});
    ASSERT_TRUE(f.requests.back().path.find("a/b?x") == std::string::npos);
}

TEST(OfficialProtocol, MaterialListAnnotatesSourceAndPinStaysLocal) {
    OfficialProtocolFixture f;
    f.adapter->mediaIndexForTest().upsert([]{
        qq_media::Entry e; e.imageId = "kept"; e.url = "qqbot-media://kept";
        e.source = qq_media::kCache; e.md5 = std::string(32, 'c'); return e;
    }());
    f.response = {{"images", json::array({
        json{{"image_id", "kept"}, {"url", "qqbot-media://kept"}, {"file_name", "a.png"}, {"expires_at", 1}},
        json{{"image_id", "other"}, {"url", "qqbot-media://other"}, {"file_name", "b.png"}, {"expires_at", 1}}
    })}, {"total", 2}};
    f.call("qq_material_list", json::object());
    ASSERT_TRUE(f.result.value("ok", false));
    ASSERT_EQ(f.result["data"]["images"][0]["source"].get<std::string>(), std::string(qq_media::kCache));
    ASSERT_EQ(f.result["data"]["images"][1]["source"].get<std::string>(), std::string(qq_media::kUntracked));
    const auto before = f.requests.size();
    f.call("qq_material_pin", {{"imageId", "kept"}});
    ASSERT_TRUE(f.result.value("ok", false));
    ASSERT_EQ(f.requests.size(), before);
    ASSERT_EQ(f.adapter->mediaIndexForTest().byId("kept")->source, std::string(qq_media::kManual));
}

TEST(OfficialProtocol, MaterialUploadRemembersCacheSourceAndQuotaEvictsOldestCache) {
    OfficialProtocolFixture f;
    f.adapter->mediaIndexForTest().upsert([]{
        qq_media::Entry e; e.imageId = "old"; e.url = "qqbot-media://old";
        e.source = qq_media::kCache; e.lastUsed = 1; e.md5 = std::string(32, '1'); return e;
    }());
    f.adapter->mediaIndexForTest().upsert([]{
        qq_media::Entry e; e.imageId = "kept"; e.url = "qqbot-media://kept";
        e.source = qq_media::kManual; e.lastUsed = 0; e.md5 = std::string(32, '2'); return e;
    }());
    const auto png = drogon::utils::base64Decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aRZkAAAAASUVORK5CYII=");
    std::string digest;
    f.adapter->setApiTransportForTest([&](auto method, const std::string& path, const json& body, auto cb) {
        if (path == "/v2/media-images/prepare") {
            digest = body["md5"].get<std::string>();
            cb(QQOfficialAdapter::apiResponseForTest(200, {{"upload_id", "upload"},
                {"presigned_url", "https://bucket.cos.ap-guangzhou.myqcloud.com/image?signature=test"}}));
            return;
        }
        if (path == "/v2/media-images/complete") {
            cb(QQOfficialAdapter::apiResponseForTest(200, {{"image_id", "new"},
                {"url", "qqbot-media://image/v1/new"}}));
            return;
        }
        cb(QQOfficialAdapter::apiResponseForTest(200, json::object()));
    });
    f.adapter->setMaterialTransportForTest([&](const auto& request, auto cb) {
        auto response = drogon::HttpResponse::newHttpResponse();
        response->addHeader("ETag", "\"" + digest + "\"");
        cb(drogon::ReqResult::Ok, response);
    });
    f.call("qq_material_upload", {{"fileName", "sample.png"},
        {"base64", drogon::utils::base64Encode(png)}, {"source", "cache"}});
    ASSERT_TRUE(f.result.value("ok", false));
    ASSERT_EQ(f.adapter->mediaIndexForTest().byId("new")->source, std::string(qq_media::kCache));
    const auto victim = f.adapter->mediaIndexForTest().oldestCache();
    ASSERT_TRUE(victim.has_value());
    ASSERT_EQ(victim->imageId, std::string("old"));
}

TEST(OfficialProtocol, V2PictureCardsAreSentUnchangedInGroupsAndPrivateChats) {
    const json body = {{"msg_type", 8}, {"card", {{"type", "tuwen"}, {"content", {
        {"title", "调查员日报"}, {"description", "本周团务"},
        {"url", "https://dice.example/news"}, {"pic_url", "https://dice.example/cover.png"}}}}}};
    for (bool group : {false, true}) {
        OfficialProtocolFixture f;
        f.call("qq_send_message", {{group ? "groupId" : "userOpenId", "peer"}, {"body", body}});
        ASSERT_TRUE(f.result.value("ok", false));
        ASSERT_EQ(f.requests.size(), size_t(1));
        ASSERT_EQ(f.requests.front().path, group ? "/v2/groups/peer/messages" : "/v2/users/peer/messages");
        ASSERT_TRUE(f.requests.front().body == body);
    }
}

TEST(OfficialProtocol, InvalidParametersCannotIssuePlatformRequests) {
    OfficialProtocolFixture f;
    const std::vector<std::pair<std::string, json>> invalid = {
        {"qq_group_info", nullptr}, {"qq_group_info", {{"groupId", 123}}}, {"qq_set_mute", {{"groupId", "g"}, {"members", json::array()}}},
        {"qq_remove_members", {{"groupId", "g"}, {"memberOpenIds", json::array({1})}}},
        {"qq_remove_members", {{"groupId", "g"}, {"memberOpenIds", json(std::vector<std::string>(21, "u"))}}},
        {"qq_join_requests", {{"groupId", "g"}, {"limit", 51}}}, {"qq_generate_share_url", {{"callbackData", std::string(33, 'x')}}},
        {"qq_panel_target", {{"panelId", "p"}, {"op", "remove"}}}, {"qq_input_notify", {{"userOpenId", "u"}, {"seconds", 61}}},
        {"qq_input_notify", {{"userOpenId", "u"}, {"seconds", "five"}}}, {"qq_wakeup_message", {{"userOpenId", "u"}, {"body", {{"event_id", "e"}}}}},
        {"qq_interaction", {{"interactionId", "i"}, {"body", {{"code", 6}}}}}, {"qq_send_message", {{"groupId", "g"}, {"body", nullptr}}}
    };
    for (const auto& [action, params] : invalid) { f.call(action, params); ASSERT_FALSE(f.result.value("ok", true)); }
    ASSERT_TRUE(f.requests.empty());
}

TEST(OfficialProtocol, MaterialUploadUsesSignedPutWithoutBotCredentialsAndChecksEtag) {
    OfficialProtocolFixture f;
    const auto png = drogon::utils::base64Decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aRZkAAAAASUVORK5CYII=");
    std::string digest;
    bool badEtag = false;
    int completed = 0, puts = 0;
    f.adapter->setApiTransportForTest([&](auto method, const std::string& path, const json& body, auto cb) {
        ASSERT_EQ(method, drogon::Post);
        if (path == "/v2/media-images/prepare") {
            ASSERT_EQ(body["content_type"].get<std::string>(), std::string("image/png"));
            ASSERT_TRUE(body["file_name"].get<std::string>().size() >= 4
                && body["file_name"].get<std::string>().substr(body["file_name"].get<std::string>().size() - 4) == ".png");
            ASSERT_EQ(body["file_size"].get<size_t>(), png.size());
            digest = body["md5"].get<std::string>();
            cb(QQOfficialAdapter::apiResponseForTest(200, {{"upload_id", "upload"}, {"presigned_url", "https://bucket.cos.ap-guangzhou.myqcloud.com/image?signature=test"}}));
        } else {
            ASSERT_EQ(path, "/v2/media-images/complete"); ++completed;
            ASSERT_EQ(body["md5"].get<std::string>(), digest);
            cb(QQOfficialAdapter::apiResponseForTest(200, {{"image_id", "image"}, {"url", "qqbot-media://image/v1/token"}}));
        }
    });
    f.adapter->setMaterialTransportForTest([&](const auto& request, auto cb) {
        ++puts;
        ASSERT_EQ(request->method(), drogon::Put);
        ASSERT_TRUE(request->getHeader("authorization").empty());
        ASSERT_EQ(request->getPath(), "/image?signature=test");
        ASSERT_EQ(request->getHeader("host"), "bucket.cos.ap-guangzhou.myqcloud.com");
        ASSERT_EQ(request->contentType(), drogon::CT_IMAGE_PNG);
        ASSERT_EQ(request->getHeader("content-type"), std::string("image/png"));
        ASSERT_EQ(request->body(), png);
        auto response = drogon::HttpResponse::newHttpResponse();
        response->addHeader("ETag", "\"" + (badEtag ? std::string(32, '0') : digest) + "\"");
        cb(drogon::ReqResult::Ok, response);
    });
    const json params{{"fileName", "sample.png"}, {"base64", drogon::utils::base64Encode(png)}};
    f.call("qq_material_upload", params);
    ASSERT_TRUE(f.result.value("ok", false)); ASSERT_EQ(completed, 1); ASSERT_EQ(puts, 1);
    badEtag = true;
    f.call("qq_material_upload", params);
    ASSERT_FALSE(f.result.value("ok", true)); ASSERT_EQ(completed, 1);
    badEtag = false;
    auto renamed = params; renamed["fileName"] = "sample.jpg";
    f.call("qq_material_upload", renamed);
    ASSERT_TRUE(f.result.value("ok", false)); ASSERT_EQ(puts, 3); ASSERT_EQ(completed, 2);
    f.adapter->setApiTransportForTest([&](auto, const auto&, const auto&, auto cb) {
        cb(QQOfficialAdapter::apiResponseForTest(200, {{"upload_id", "upload"}, {"presigned_url", "https://127.0.0.1/image"}}));
    });
    f.call("qq_material_upload", params); ASSERT_FALSE(f.result.value("ok", true)); ASSERT_EQ(puts, 3);
}

TEST(OfficialProtocol, MaterialUploadCompletesWithLocalMd5WhenEtagHeaderMissing) {
    OfficialProtocolFixture f;
    const auto png = drogon::utils::base64Decode("iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aRZkAAAAASUVORK5CYII=");
    std::string digest;
    int completed = 0;
    f.adapter->setApiTransportForTest([&](auto, const std::string& path, const json& body, auto cb) {
        if (path == "/v2/media-images/prepare") {
            digest = body["md5"].get<std::string>();
            cb(QQOfficialAdapter::apiResponseForTest(200, {{"upload_id", "upload"},
                {"presigned_url", "https://bucket.cos.ap-guangzhou.myqcloud.com/image?signature=test"}}));
            return;
        }
        ASSERT_EQ(path, "/v2/media-images/complete");
        ++completed;
        ASSERT_EQ(body["md5"].get<std::string>(), digest);
        cb(QQOfficialAdapter::apiResponseForTest(200, {{"image_id", "image"}, {"url", "qqbot-media://image/v1/token"}}));
    });
    f.adapter->setMaterialTransportForTest([&](const auto&, auto cb) {
        cb(drogon::ReqResult::Ok, drogon::HttpResponse::newHttpResponse());
    });
    f.call("qq_material_upload", {{"fileName", "sample.png"}, {"base64", drogon::utils::base64Encode(png)}});
    ASSERT_TRUE(f.result.value("ok", false));
    ASSERT_EQ(completed, 1);
}

TEST(OfficialProtocol, PictureCardsRejectBadLimitsAndInsecureUrls) {
    OfficialProtocolFixture f;
    json content{{"title", "标题"}, {"description", "说明"}, {"url", "https://example.com"}, {"pic_url", "https://example.com/image.png"}};
    for (auto entry : std::vector<std::pair<std::string, std::string>>{{"title", ""}, {"title", std::string(51, 'a')},
             {"description", std::string(201, 'a')}, {"url", "http://example.com"}, {"pic_url", "javascript:alert(1)"}}) {
        auto changed = content; changed[entry.first] = entry.second;
        f.call("qq_send_message", {{"groupId", "g"}, {"body", {{"msg_type", 8}, {"card", {{"type", "tuwen"}, {"content", changed}}}}}});
        ASSERT_FALSE(f.result.value("ok", true));
    }
    ASSERT_TRUE(f.requests.empty());
}

TEST(OfficialProtocol, InteractionsParseRFC3339AndAcknowledgeOnlyButtonsAndMenusOnce) {
    OfficialProtocolFixture f;
    const json click = {{"id", "click-1"}, {"type", 11}, {"scene", "c2c"}, {"user_openid", "u"},
        {"timestamp", "2026-10-09T18:37:20+08:00"}, {"data", {{"resolved", {{"button_data", ".dangerous-command"}}}}}};
    f.adapter->dispatchForTest("INTERACTION_CREATE", click);
    ASSERT_EQ(f.requests.size(), size_t(1)); ASSERT_EQ(f.requests[0].path, "/interactions/click-1");
    ASSERT_EQ(f.requests[0].body.value("code", -1), 0); ASSERT_EQ(f.events[0].userId, "u");
    ASSERT_EQ(f.events[0].timestamp, qqprotocol::timestamp("2026-10-09T10:37:20Z", -1)); ASSERT_TRUE(f.messages.empty());
    f.adapter->dispatchForTest("INTERACTION_CREATE", click);
    ASSERT_EQ(f.requests.size(), size_t(1)); ASSERT_EQ(f.events.size(), size_t(1));
    for (int type : {13, 14, 15, 16, 18, 19, 20}) {
        auto notice = click; notice["id"] = "notice-" + std::to_string(type); notice["type"] = type;
        f.adapter->dispatchForTest("INTERACTION_CREATE", notice);
    }
    ASSERT_EQ(f.requests.size(), size_t(1)); ASSERT_EQ(f.events.size(), size_t(8));
    f.call("qq_interaction", {{"interactionId", "click-1"}}); ASSERT_FALSE(f.result.value("ok", true));
}

TEST(OfficialProtocol, ManualInteractionModeAllowsCustomResponseWithoutAutomaticAck) {
    OfficialProtocolFixture f;
    f.adapter->configure({{"appId", "app"}, {"appSecret", "fixture"}, {"autoAcknowledgeInteractions", false}});
    f.adapter->dispatchForTest("INTERACTION_CREATE", {{"id", "manual"}, {"type", 12}, {"user_openid", "u"}, {"timestamp", "2026-10-09T18:37:20+08:00"}});
    ASSERT_TRUE(f.requests.empty()); ASSERT_FALSE(f.events[0].extra.value("interaction_ack_automatic", true));
    f.call("qq_interaction", {{"interactionId", "manual"}, {"body", {{"code", 4}}}});
    ASSERT_TRUE(f.result.value("ok", false)); ASSERT_EQ(f.requests[0].body.value("code", -1), 4);
}

TEST(OfficialProtocol, SubscriptionStatusesKeepTheirOwnerAndTemplateResults) {
    OfficialProtocolFixture f;
    const auto results = json::array({{{"template_id", 10001}, {"op", 1}, {"subscribe_id", "opaque"}, {"update_ts", 1000}}});
    f.adapter->dispatchForTest("SUBSCRIBE_MESSAGE_STATUS", {{"openid", "u"}, {"result", results}});
    ASSERT_EQ(f.events.size(), size_t(1)); ASSERT_EQ(f.events[0].userId, "u");
    ASSERT_EQ(f.events[0].extra["subscription_results"], results); ASSERT_TRUE(f.requests.empty());
}

TEST(OfficialProtocol, DeduplicationIncludesMessageIndexAndDoesNotOverwriteFreshNames) {
    OfficialProtocolFixture f;
    json message = {{"id", "shared-id"}, {"content", ".r"}, {"author", {{"user_openid", "u"}, {"username", "旧名"}}},
        {"message_scene", {{"ext", json::array({"msg_idx=one"})}}}};
    f.adapter->dispatchForTest("C2C_MESSAGE_CREATE", message);
    auto newer = message; newer["id"] = "new-id"; newer["author"]["username"] = "新名";
    f.adapter->dispatchForTest("C2C_MESSAGE_CREATE", newer); f.adapter->dispatchForTest("C2C_MESSAGE_CREATE", message);
    ASSERT_EQ(f.messages.size(), size_t(2)); ASSERT_EQ(f.adapter->getUserName("u"), "新名");
    message["message_scene"]["ext"] = json::array({"msg_idx=two"}); message["author"]["username"] = "新名";
    f.adapter->dispatchForTest("C2C_MESSAGE_CREATE", message); ASSERT_EQ(f.messages.size(), size_t(3));
    ASSERT_EQ(f.messages.back().extra.value("message_reference_id", std::string()), "two");
}

TEST(OfficialProtocol, QuotePayloadUsesThePlatformReferenceIndex) {
    OfficialProtocolFixture f; Message message; message.type = MessageType::kGroup;
    message.id = "provider-message-id"; message.extra = {{"message_reference_id", "REFIDX_native"}, {"__qq_quote_reference", message.id}};
    ASSERT_EQ(f.adapter->textPayload(message, "reply", ContentFormat::kPlainText)["message_reference"]["message_id"].get<std::string>(), "REFIDX_native");
    message.extra.erase("message_reference_id");
    const auto legacy = f.adapter->textPayload(message, "reply", ContentFormat::kPlainText);
    ASSERT_FALSE(legacy.contains("message_reference"));
    ASSERT_EQ(legacy["content"].get<std::string>(), "reply");
    message.id.clear();
    message.extra = {{"message_reference_id", "REFIDX_native"}};
    ASSERT_FALSE(f.adapter->textPayload(message, "reply", ContentFormat::kPlainText).contains("message_reference"));
}

TEST(OfficialProtocol, BotStateSuppliesGroupSpecificSelfRoleAndHasItsOwnPermissionBackoff) {
    OfficialProtocolFixture f; f.response = {{"member_openid", "group-specific-bot"}, {"member_role", "admin"}};
    ASSERT_EQ(f.adapter->getSelfRole("g"), "admin"); ASSERT_EQ(f.requests[0].path, "/v2/groups/g/bot_state");
    ASSERT_EQ(f.adapter->getSelfRole("g"), "admin"); ASSERT_EQ(f.requests.size(), size_t(1));
    OfficialProtocolFixture denied; denied.response = {{"err_code", 11253}};
    ASSERT_TRUE(denied.adapter->getSelfRole("g").empty()); denied.adapter->getSelfRole("other");
    ASSERT_EQ(denied.requests.size(), size_t(1));
}

TEST(OfficialProtocol, ManagementQueriesAlsoPopulateNamesWithoutGrantingGroupMembership) {
    OfficialProtocolFixture f;
    for (const auto& pair : std::vector<std::pair<std::string, std::string>>{{"qq_get_mute", "members"}, {"qq_join_requests", "list"}, {"qq_blacklist", "users"}}) {
        f.response = {{pair.second, json::array({{{"member_openid", pair.first}, {"username", "查询昵称"}}})}};
        f.call(pair.first, {{"groupId", "g"}}); ASSERT_EQ(f.adapter->getUserName(pair.first), "查询昵称");
    }
    f.response = {{"members", json::array()}, {"next_cursor", ""}};
    ASSERT_TRUE(f.adapter->getMembers("g").empty());
}

TEST(OfficialProtocol, MenuSwitchesAndPanelTargetsAreNotDroppedByTheActionBridge) {
    OfficialProtocolFixture f;
    const json menu = {{"menu", {{"items", json::array({{{"type", "switch"}, {"name", "联网"}, {"switch", {{"switch_id", "search"}, {"default", false}}}}})}}}};
    f.call("qq_set_menu", {{"body", menu}}); ASSERT_EQ(f.requests[0].body, menu);
    f.call("qq_panel_target", {{"panelId", "panel/id"}, {"op", "add"}, {"groupOpenIds", json::array({"group"})}});
    ASSERT_EQ(f.requests[1].path, "/v2/panels/panel%2Fid/target");
    ASSERT_EQ(f.requests[1].body["group_openids"], json::array({"group"}));
}

TEST(OfficialProtocol, AnnouncementsForwardOpaqueCursorAndLimit) {
    OfficialProtocolFixture f;
    f.response = {{"announces", json::array({{{"type","instruction"},{"content","welcome"}}})},{"next_cursor","x+/="}};
    f.call("qq_group_announces", {{"groupId","g"}});
    ASSERT_EQ(f.requests.back().body.at("limit"), 10);
    ASSERT_EQ(f.result.at("data").at("next_cursor"), "x+/=");
    f.call("qq_group_announces", {{"groupId","g"},{"cursor","x+/="},{"limit",50}});
    ASSERT_EQ(f.requests.back().body.at("cursor"), "x+/=");
    f.call("qq_group_announces", {{"groupId","g"},{"limit",51}});
    ASSERT_FALSE(f.result.value("ok",true));
    ASSERT_EQ(f.requests.size(), size_t(2));
}

TEST(OfficialProtocol, RoleAndGrantChangesRestrictRecallToRecentOrdinaryMembers) {
    OfficialProtocolFixture f;
    const auto now = std::time(nullptr);
    f.adapter->setNameTimeForTest(now);
    f.response = {{"member_openid","bot"},{"member_role","admin"},{"admin_permissions", json::array({
        {{"permission","recall_others_message"},{"group_authorized",true}},
        {{"permission","at_all_members"},{"group_authorized",true}}})}};
    f.call("qq_bot_state", {{"groupId","g"}});
    for (const std::string role : {"member","admin","owner"}) {
        f.adapter->dispatchForTest("GROUP_MESSAGE_CREATE", {{"group_openid","g"},{"id","m"+role},{"timestamp",now},
            {"author",{{"member_openid","u"+role},{"member_role",role}}},{"content","hello"}});
        f.call("qq_check_recall", {{"groupId","g"},{"messageId","m"+role}});
        ASSERT_EQ(f.result.at("data").value("can_recall_member",false),role=="member");
    }
    const json target = {{"groupId","g"},{"messageId","mmember"}};
    f.call("qq_check_recall", {{"groupId","other"},{"messageId","mmember"}});
    ASSERT_FALSE(f.result.at("data").value("can_recall_member",true));
    f.adapter->dispatchForTest("GROUP_BOT_PERMISSION_CHANGE", {{"group_openid","g"},{"bot_openid","bot"},
        {"op_member_openid","op"},{"changes",json::array({{{"permission","recall_others_message"},{"enabled",false}}})}});
    ASSERT_EQ(f.events.back().operatorId, "op");
    ASSERT_EQ(f.events.back().groupId, "g");
    f.call("qq_recall_member", target);
    ASSERT_FALSE(f.result.value("ok",true));
    f.call("qq_bot_state", {{"groupId","g"}});
    ASSERT_EQ(f.result.at("data").at("admin_permissions").size(), size_t(2));
    f.adapter->dispatchForTest("GROUP_MEMBER_ROLE_CHANGE", {{"group_openid","g"},{"member_openid","bot"},{"member_role","member"}});
    ASSERT_EQ(f.adapter->getSelfRole("g"), "member");
    f.call("qq_bot_state", {{"groupId","g"}});
    ASSERT_TRUE(f.result.at("data").at("admin_permissions").empty());
    f.adapter->setNameTimeForTest(now+120);
    f.call("qq_check_recall", target);
    ASSERT_FALSE(f.result.at("data").value("can_recall_member",true));
}

TEST(OfficialProtocol, GroupQuotaSharesSequenceUntilPlatformRejectionOrFifty) {
    catofficial::PassiveReplies replies;
    for (int seq=1; seq<=5; ++seq) ASSERT_EQ(replies.reserveGroupSeq("m"),seq);
    ASSERT_EQ(replies.reserveGroupSeq("m"),6);
    replies.exhaustGroup("m");
    ASSERT_EQ(replies.reserveGroupSeq("m"),0);
    for (int seq=1; seq<=50; ++seq) ASSERT_EQ(replies.reserveGroupSeq("other"),seq);
    ASSERT_EQ(replies.reserveGroupSeq("other"),0);
}

TEST(OfficialProtocol, RecallUsesOnlyMatchingAdapterAndGroupAndConsumesMessage) {
    OfficialProtocolFixture a, b;
    const auto now = std::time(nullptr);
    a.adapter->setNameTimeForTest(now);
    b.adapter->setNameTimeForTest(now);
    b.adapter->configure({{"appId","other-app"},{"appSecret","fixture-only"}});
    a.response = b.response = {{"member_openid","bot"},{"member_role","admin"},
        {"admin_permissions",json::array({{{"permission","recall_others_message"},{"group_authorized",true}}})}};
    const json params = {{"groupId","same-group"},{"messageId","message-1"}};
    a.adapter->dispatchForTest("GROUP_MESSAGE_CREATE", {{"group_openid","same-group"},{"id","message-1"},
        {"timestamp",now-119},{"author",{{"member_openid","u"},{"member_role","member"}}},{"content","hello"}});
    b.call("qq_recall_member",params);
    ASSERT_FALSE(b.result.value("ok",true));
    ASSERT_EQ(b.requests.size(),size_t(1));
    a.call("qq_check_recall",params);
    ASSERT_TRUE(a.result["data"].value("can_recall_member",false));
    a.response = json::object();
    a.call("qq_recall_member",params);
    ASSERT_TRUE(a.result.value("ok",false));
    ASSERT_EQ(a.requests.back().method,drogon::Delete);
    ASSERT_EQ(a.requests.back().path,"/v2/groups/same-group/messages/message-1");
    a.call("qq_check_recall",params);
    ASSERT_FALSE(a.result["data"].value("can_recall_member",true));
}

TEST(OfficialProtocol, BorrowedGroupRepliesUseEventTimeAndNeverSwitchSenders) {
    OfficialProtocolFixture f;
    const auto now = std::time(nullptr);
    f.adapter->setNameTimeForTest(now);
    for (const auto offset : {0, 10}) {
        f.adapter->dispatchForTest("GROUP_MESSAGE_CREATE", {{"group_openid","g"},
            {"id",offset ? "older" : "newer"},{"timestamp",now-offset},
            {"author",{{"member_openid","sender"}}},{"content","hello"}});
    }
    int seq = 0;
    ASSERT_TRUE(f.adapter->reservePrivateReplyForTest("someone-else",seq).empty());
    for (int n=1; n<=6; ++n) {
        ASSERT_EQ(f.adapter->reservePrivateReplyForTest("sender",seq),"newer");
        ASSERT_EQ(seq,n);
    }
    f.adapter->setNameTimeForTest(now+3600);
    ASSERT_TRUE(f.adapter->reservePrivateReplyForTest("sender",seq).empty());
}

TEST(OfficialProtocol, SuggestionsOnlyReachValidDirectMessagesAndFinalStreamParts) {
    OfficialProtocolFixture f;
    const auto prompts = json::array({json{{"text",".r"}},json{{"text","继续"}},json{{"text","一二三四五六七八九十一二三四五六七八九十"}}});
    for (int type : {0, 2}) {
        json body{{"msg_type",type},{"suggest_prompt",prompts}};
        if (type == 0) body["content"] = "hello"; else body["markdown"] = {{"content","hi"}};
        f.call("qq_send_message", {{"userOpenId","u"},{"body",body}});
        ASSERT_TRUE(f.result.value("ok",false));
        ASSERT_EQ(f.requests.back().body,body);
        f.call("qq_send_message", {{"groupId","g"},{"body",body}});
        ASSERT_FALSE(f.result.value("ok",true));
    }
    for (int state : {1, 10, 11, 20}) {
        json body{{"input_state",state},{"content_raw",""},{"index",2},{"stream_msg_id","stream"},{"suggest_prompt",prompts}};
        f.call("qq_stream_message", {{"userOpenId","u"},{"body",body}});
        ASSERT_EQ(f.result.value("ok",false), state == 20);
        if (state == 20) ASSERT_EQ(f.requests.back().body, body);
    }
    json tooMany = prompts;
    tooMany.push_back({{"text","four"}});
    for (const auto& bad : {json("a"), json::array(), tooMany, json::array({json{{"text","  "}}}),
                            json::array({json{{"text",123}}}), json::array({json{{"text","一二三四五六七八九十一二三四五六七八九十多"}}})}) {
        f.call("qq_send_message", {{"userOpenId","u"},{"body",{{"content","hi"},{"suggest_prompt",bad}}}});
        ASSERT_FALSE(f.result.value("ok",true));
    }
    f.call("qq_send_message", {{"userOpenId","u"},{"body",{{"msg_type",7},{"suggest_prompt",prompts}}}});
    ASSERT_FALSE(f.result.value("ok",true));
    ASSERT_EQ(f.requests.size(),size_t(3));
}

TEST(OfficialProtocol, ScopeChangeCanBeUsedOnlyOnceAndOnlyInItsGroup) {
    OfficialProtocolFixture f;
    const json data{{"group_openid","g"},{"recv_msg_setting","mention_and_context"}};
    f.adapter->dispatchForTest("GROUP_BOT_RECV_SCOPE_CHANGE",data,"scope");
    Message m; m.type = MessageType::kGroup; m.platform = "qq_official";
    auto send = [&](const std::string& group) {
        m.targetId = group;
        f.adapter->sendPanelGroupText(m, "hi", [](json){});
        return f.requests.back().body;
    };
    ASSERT_FALSE(send("other").contains("event_id"));
    ASSERT_EQ(send("g").value("event_id",std::string()),"scope");
    f.adapter->dispatchForTest("GROUP_BOT_RECV_SCOPE_CHANGE",data,"scope");
    f.adapter->dispatchForTest("GROUP_MSG_RECEIVE",data,"retired");
    ASSERT_FALSE(send("g").contains("event_id"));
    f.adapter->dispatchForTest("GROUP_BOT_RECV_SCOPE_CHANGE",data,"new-scope");
    f.adapter->dispatchForTest("GROUP_DEL_ROBOT",data,"removed");
    ASSERT_FALSE(send("g").contains("event_id"));
}

TEST(OfficialProtocol, PanelTextWaitsForQQMessageIdAndReportsRejection) {
    OfficialProtocolFixture f;
    Message original;
    original.platform = "qq_official";
    original.type = MessageType::kGroup;
    original.targetId = "g";
    original.id = "incoming";
    f.response = {{"id","sent-id"}};
    int completed = 0;
    auto done = [&](json reply) { ++completed; f.result = std::move(reply); };
    ASSERT_TRUE(f.adapter->sendPanelGroupText(original, "hello", done));
    ASSERT_EQ(f.requests.at(0).path, "/v2/groups/g/messages");
    ASSERT_EQ(f.requests.at(0).body.at("msg_id"), "incoming");
    ASSERT_EQ(f.result.at("data").at("id"), "sent-id");
    f.response = {{"code",40034128},{"message","expired"}};
    ASSERT_TRUE(f.adapter->sendPanelGroupText(original, "over limit", done));
    ASSERT_FALSE(f.result.value("ok",true));
    ASSERT_TRUE(f.adapter->sendPanelGroupText(original, "over limit", done));
    ASSERT_FALSE(f.result.value("ok",true));
    ASSERT_EQ(completed,3);
    ASSERT_EQ(f.requests.size(),size_t(2));
    ASSERT_FALSE(f.adapter->sendPanelGroupText(original,"[CQ:image,file=https://example.org/image.jpg]",done));
}
