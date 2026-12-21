#include "test_framework.h"
#include "service/feedback_service.h"
#include "service/sso_auth.h"
#include <chrono>
#include <filesystem>

namespace {
using namespace dice::feedback;
using FBJson = nlohmann::json;
Sender player() {
    return {"onebot_v11", "1", "9000", "3000", "阿澈", "2000", "v1", false, false, ""};
}

TEST(Feedback, PrivateScopeAndMasterInbox) {
    Center c;
    std::vector<bool> calls;
    c.open(":memory:", [&](auto&, bool owner) { calls.push_back(owner); });
    auto a = player();
    auto out = c.command(a, "骰子偶尔不回复");
    auto id = out.at("id").get<std::string>();
    ASSERT_TRUE(id.starts_with("M") && calls.front());
    ASSERT_EQ(c.command(a, id).at("error"), FBJson("private"));
    ASSERT_EQ(c.command(a, "骰子偶尔不回复").at("error"), FBJson("duplicate"));
    a.privateChat = true;
    auto b = a;
    b.uid = "4000";
    ASSERT_TRUE(c.command(b, id).contains("error"));
    b.master = true;
    b.adapter = "2";
    ASSERT_TRUE(c.command(b, id).contains("error"));
    b.adapter = "1";
    ASSERT_EQ(c.command(b, id).at("messages").size(), size_t(1));
    ASSERT_TRUE(c.command(b, "reply " + id + " 正在排查").contains("id"));
    ASSERT_TRUE(!calls.back());
    ASSERT_EQ(c.command(a, id)["messages"].size(), size_t(2));
    ASSERT_EQ(c.command(a, "list").at("items").size(), size_t(1));
    ASSERT_TRUE(c.command(a, "close " + id).contains("id"));
    const auto delivered = calls.size();
    ASSERT_TRUE(c.command(a, "close " + id).contains("error"));
    ASSERT_EQ(calls.size(), delivered);
    ASSERT_TRUE(c.command(a, "reply " + id + " more").contains("error"));
    ASSERT_TRUE(c.panel({{"action", "delete"}, {"id", id}}).contains("deleted"));
    ASSERT_TRUE(c.command(a, id).contains("error"));
}

TEST(Feedback, ConsentNetworkFailureAndPrivateCloudThread) {
    Center c;
    FBJson sent;
    int calls = 0, notifications = 0;
    c.open(
        ":memory:", [&](auto&, bool) { ++notifications; },
        [&](const auto&, const std::string& token, const FBJson& payload) -> FBJson {
            if (token.size() != 64)
                throw std::runtime_error("token");
            sent = payload;
            if (++calls == 1)
                return nullptr;
            return {{"id", payload.at("id")},
                    {"status", "processing"},
                    {"messages", FBJson::array({{{"role", "team"}, {"text", "ok"}}})}};
        });
    auto a = player();
    auto code = c.command(a, "dev Something broke").at("confirm").get<std::string>();
    ASSERT_FALSE(c.syncOne());
    auto b = a;
    b.uid = "other";
    ASSERT_TRUE(c.command(b, "confirm " + code).contains("error"));
    auto result = c.command(a, "confirm " + code);
    ASSERT_TRUE(result.at("id").get<std::string>().starts_with("D"));
    ASSERT_TRUE(c.command(a, "confirm " + code).contains("error"));
    ASSERT_TRUE(c.syncOne());
    ASSERT_FALSE(sent.contains("group") || sent.contains("uid") || sent.contains("name") || sent.contains("owner"));
    ASSERT_FALSE(result.contains("token"));
    a.privateChat = true;
    ASSERT_EQ(c.command(a, result["id"]).at("sync"), FBJson("failed"));
    ASSERT_TRUE(c.panel({{"action", "list"}})["items"].empty());
    ASSERT_TRUE(c.panel({{"action", "detail"}, {"id", result["id"]}}).contains("error"));
    c.panel({{"action", "settings"}, {"enabled", false}});
    ASSERT_TRUE(c.command(a, "dev Hello").contains("error"));
    ASSERT_EQ(notifications, 0);
}

TEST(Feedback, ForwardOnlyTheApprovedTextAndRelayReleaseOnce) {
    Center c;
    FBJson sent;
    int replies = 0;
    c.open(
        ":memory:",
        [&](auto&, bool master) {
            if (!master)
                ++replies;
        },
        [&](const auto&, const auto&, const FBJson& payload) -> FBJson {
            sent = payload;
            return {{"id", payload.at("id")},
                    {"status", "closed"},
                    {"messages", FBJson::array({{{"role", "user"}, {"text", payload.at("text")}},
                                                {{"role", "team"}, {"text", "fixed"}, {"event", "released"}}})}};
        });
    auto a = player();
    auto id = c.command(a, "private account")["id"];
    auto d = c.panel({{"action", "forward"}, {"id", id}, {"text", "edited"}, {"environment", false}});
    ASSERT_TRUE(d.contains("id") && !d.contains("token"));
    ASSERT_TRUE(c.syncOne());
    ASSERT_FALSE(c.syncOne());
    ASSERT_EQ(sent.at("text"), FBJson("edited"));
    ASSERT_FALSE(sent.contains("environment") || sent.contains("source") || sent.contains("token"));
    ASSERT_EQ(replies, 1);
    ASSERT_EQ(c.panel({{"action", "detail"}, {"id", id}}).at("status"), FBJson("closed"));
    ASSERT_TRUE(c.panel({{"action", "forward"}, {"id", id}, {"text", "second"}}).contains("error"));
}
} // namespace

TEST(Feedback, RestartDrainsOutboxAndNeverRepeatsTeamReply) {
    using dice::feedback::Center;
    using J = nlohmann::json;
    auto file =
        std::filesystem::temp_directory_path() /
        ("dice-feedback-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + ".db");
    std::string id;
    {
        Center c;
        c.open(file.string());
        id = c.panel({{"action", "submit"}, {"text", "offline"}}).at("id").get<std::string>();
        c.panel({{"action", "settings"}, {"enabled", false}});
        ASSERT_FALSE(c.syncOne());
    }
    int requests = 0;
    {
        Center c;
        c.open(file.string(), {}, [&](const auto& path, const auto&, const J& form) -> J {
            ++requests;
            if (requests == 1 && (path != "/v1/tickets" || form.at("text") != "offline"))
                throw std::runtime_error("wrong outbox item");
            return {{"id", id},
                    {"status", requests == 1 ? "processing" : "closed"},
                    {"messages", J::array({{{"role", "user"}, {"text", "offline"}},
                                           {{"role", "team"}, {"text", "response"}}})}};
        });
        ASSERT_FALSE(c.syncOne());
        c.panel({{"action", "settings"}, {"enabled", true}});
        ASSERT_TRUE(c.syncOne());
        auto detail = c.panel({{"action", "detail"}, {"id", id}});
        ASSERT_EQ(detail.at("messages").size(), size_t(2));
        ASSERT_FALSE(detail.contains("token") || detail.contains("pending"));
        c.panel({{"action", "retry"}, {"id", id}});
        ASSERT_TRUE(c.syncOne());
        ASSERT_EQ(c.panel({{"action", "list"}})["items"][0]["unread"], J(false));
        ASSERT_FALSE(c.syncOne());
    }
    std::filesystem::remove(file);
    ASSERT_EQ(requests, 2);
    ASSERT_TRUE(dice::sso::blockedForRestrictedAdmin("GET", "/api/feedback"));
    ASSERT_TRUE(dice::sso::blockedForRestrictedAdmin("POST", "/api/feedback"));
}

TEST(Feedback, RejectFloodingAndForeignOwners) {
    using J = nlohmann::json;
    dice::feedback::Center c;
    c.open(":memory:");
    auto a = player();
    a.native = "a";
    auto id = c.command(a, "first").at("id").get<std::string>();
    a.native = "b";
    a.privateChat = true;
    ASSERT_EQ(c.command(a, id)["error"], J("missing"));
    a.native = "a";
    for (int i = 0; i < 4; ++i)
        ASSERT_TRUE(c.command(a, "report" + std::to_string(i)).contains("id"));
    ASSERT_EQ(c.command(a, "extra")["error"], J("rate"));
    ASSERT_TRUE(c.panel({{"action", "submit"}, {"text", "body"}, {"category", "invalid"}}).contains("error"));
    ASSERT_EQ(c.panel({{"action", "submit"},
                       {"text", "body"},
                       {"attachments", J::array({{{"name", "a"}, {"type", "file"}, {"data", "AAAA"}}})}})["error"],
              J("invalid"));
}

TEST(Feedback, ServerRejectionStopsRetryingUntilManualRetry) {
    using J = nlohmann::json;
    dice::feedback::Center c;
    int requests = 0;
    c.open(":memory:", {}, [&](const auto&, const auto&, const J& form) -> J {
        if (++requests == 1)
            return {{"error", "size"}};
        return {{"id", form.at("id")}, {"status", "open"}, {"messages", J::array({{{"role", "user"}, {"text", "body"}}})}};
    });
    auto id = c.panel({{"action", "submit"}, {"text", "body"}}).at("id").get<std::string>();
    ASSERT_TRUE(c.syncOne());
    auto detail = c.panel({{"action", "detail"}, {"id", id}});
    ASSERT_EQ(detail.at("sync"), J("rejected"));
    ASSERT_EQ(detail.at("retryError"), J("size"));
    ASSERT_FALSE(c.syncOne()); // no automatic retry after a final answer
    ASSERT_EQ(c.panel({{"action", "reply"}, {"id", id}, {"text", "more"}}).at("error"), J("size"));
    c.panel({{"action", "retry"}, {"id", id}});
    ASSERT_TRUE(c.syncOne());
    ASSERT_EQ(c.panel({{"action", "detail"}, {"id", id}}).at("sync"), J("sent"));
    ASSERT_EQ(requests, 2);
}

TEST(Feedback, RejectedReplyIsDroppedSoTheThreadStaysUsable) {
    using J = nlohmann::json;
    dice::feedback::Center c;
    int requests = 0;
    c.open(":memory:", {}, [&](const auto&, const auto&, const J& form) -> J {
        ++requests;
        if (form.value("action", "") == "reply")
            return {{"error", "invalid"}};
        return {{"id", form.value("id", std::string())}, {"status", "open"},
                {"messages", J::array({{{"role", "user"}, {"text", "body"}}})}};
    });
    auto id = c.panel({{"action", "submit"}, {"text", "body"}}).at("id").get<std::string>();
    ASSERT_TRUE(c.syncOne());
    ASSERT_TRUE(c.panel({{"action", "reply"}, {"id", id}, {"text", "more"}}).contains("id"));
    ASSERT_TRUE(c.syncOne());
    auto detail = c.panel({{"action", "detail"}, {"id", id}});
    ASSERT_EQ(detail.at("sync"), J("rejected"));
    ASSERT_FALSE(c.syncOne());
    ASSERT_TRUE(c.panel({{"action", "reply"}, {"id", id}, {"text", "again"}}).contains("id"));
}

TEST(Feedback, AttachmentLimitCountsDecodedBytesLikeTheServer) {
    using J = nlohmann::json;
    dice::feedback::Center c;
    c.open(":memory:");
    auto submit = [&](size_t encoded) {
        return c.panel({{"action", "submit"},
                        {"text", "body " + std::to_string(encoded)},
                        {"attachments", J::array({{{"name", "a.txt"}, {"type", "text/plain"},
                                                   {"data", std::string(encoded, 'A')}}})}});
    };
    ASSERT_TRUE(submit(4u * 1024 * 1024).contains("id"));          // exactly 3 MiB decoded
    ASSERT_EQ(submit(4u * 1024 * 1024 + 4).at("error"), J("size")); // 3 bytes over
}

TEST(Feedback, RelayedFixNoticeKeepsTheVersionForTheLocalThread) {
    using J = nlohmann::json;
    dice::feedback::Center c;
    c.open(":memory:", {}, [&](const auto&, const auto&, const J& form) -> J {
        return {{"id", form.at("id")}, {"status", "closed"}, {"version", "3.2.0"},
                {"messages", J::array({{{"role", "user"}, {"text", "x"}},
                                       {{"role", "team"}, {"text", "已修复"}, {"event", "released"}}})}};
    });
    auto local = c.command(player(), "report").at("id").get<std::string>();
    c.panel({{"action", "forward"}, {"id", local}, {"text", "edited"}});
    ASSERT_TRUE(c.syncOne());
    auto detail = c.panel({{"action", "detail"}, {"id", local}});
    ASSERT_EQ(detail.at("version"), J("3.2.0"));
    ASSERT_EQ(detail.at("messages").back().at("event"), J("released"));
}
