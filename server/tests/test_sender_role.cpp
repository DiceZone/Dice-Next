#include "test_framework.h"
#include "adapter/onebot_member_roles.h"
#include "core/command_router.h"
#include "storage/group_account_settings.h"

#include <chrono>
#include <filesystem>

using namespace dice;
using onebot_members::RoleCache;

namespace {
struct RoleTempDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("dicenext-sender-role-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    RoleTempDir() { std::filesystem::create_directory(path); }
    ~RoleTempDir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};

class RoleAdapter final : public IAdapter {
public:
    RoleCache roles;
    bool canQuery = true;
    mutable int refreshes = 0;
    std::vector<std::string> kicked, banned;
    std::string id() const override { return "role-test"; }
    std::string name() const override { return id(); }
    std::string platform() const override { return "onebot_v11"; }
    std::string version() const override { return "test"; }
    bool configure(const json&) override { return true; }
    bool start() override { return true; }
    void stop() override {}
    bool isConnected() const override { return true; }
    std::string lastError() const override { return {}; }
    void sendMessage(const Message&) override {}
    void sendReply(const Message&, const std::string&) override {}
    void onMessage(MessageCallback) override {}
    std::string getLoginId() const override { return "9000"; }
    std::string getLoginName() const override { return "test"; }
    std::string getGroupName(const std::string&) const override { return {}; }
    std::vector<std::string> getGroupMemberList(const std::string&) const override { return {}; }
    bool isGroupAdmin(const std::string& g, const std::string& u) const override { return roles.get(g, u) == "admin"; }
    bool isGroupOwner(const std::string& g, const std::string& u) const override { return roles.get(g, u) == "owner"; }
    void refreshMemberRole(const std::string&, const std::string&) override { ++refreshes; }
    bool canQueryMemberRole(const std::string&, const std::string&) const override { return canQuery; }
    std::string getSelfRole(const std::string&) const override { return "owner"; }
    void setGroupKick(const std::string&, const std::string& user) override { kicked.push_back(user); }
    void setGroupBan(const std::string&, const std::string& user, int) override { banned.push_back(user); }
};

struct RoleFixture {
    RoleTempDir dir;
    Database db;
    ConfigManager cfg{u8str(dir.path / "config")};
    DiceEngine engine{cfg};
    I18n i18n{u8str(std::filesystem::path(__FILE__).parent_path().parent_path() / "i18n")};
    LocaleResolver resolver{db, cfg};
    CharacterCardStore cards{db};
    CardDeck deck;
    AdapterManager adapters{db};
    CommandRouter router{db, cfg, engine, i18n, resolver, cards, deck, adapters};
    std::shared_ptr<RoleAdapter> adapter = std::make_shared<RoleAdapter>();
    Message msg;
    RoleFixture() {
        if (!db.open(u8str(dir.path / "test.db"))) throw std::runtime_error("cannot open test database");
        cfg.resetDefault(); i18n.load();
        adapters.registerAdapter(adapter);
        msg.platform = "onebot_v11"; msg.adapterId = "role-test"; msg.selfId = "9000";
        msg.senderId = "10001"; msg.senderName = "希亚"; msg.targetId = "20001";
        msg.type = MessageType::kGroup; msg.extra = {{"role", ""}};
    }
    bool needs(const std::string& text) { msg.content = text; msg.rawContent = text; return router.needsSenderRole(msg); }
    void setting(const std::string& key, const std::string& value) {
        setAccountGroupSetting(*db.getStorage(), msg.adapterId, msg.platform, msg.targetId, msg.targetId, key, value);
    }
};
} // namespace

TEST(SenderRole, OpenopqMemberClaimIsNotTrusted) {
    using onebot_members::senderRole;
    ASSERT_EQ(senderRole("member", true, ""), "");
    ASSERT_EQ(senderRole("member", true, "admin"), "admin");
    ASSERT_EQ(senderRole("admin", true, "member"), "admin");
    ASSERT_EQ(senderRole("owner", true, ""), "owner");
    ASSERT_EQ(senderRole("", true, "owner"), "owner");
    // 其他协议端说的 member 照旧可信；没写时用查到的。
    ASSERT_EQ(senderRole("member", false, "admin"), "member");
    ASSERT_EQ(senderRole("", false, "admin"), "admin");
}

TEST(SenderRole, CacheExpiresAndFollowsAdminNotices) {
    RoleCache cache;
    const auto start = RoleCache::Clock::now();
    cache.put("20001", "10001", "admin", start);
    ASSERT_EQ(cache.get("20001", "10001", start + std::chrono::minutes(9)), "admin");
    ASSERT_EQ(cache.get("20001", "10001", start + std::chrono::minutes(10)), "");
    ASSERT_EQ(cache.get("20002", "10001", start), "");

    cache.adminChanged("20001", "10001", "unset", start);
    ASSERT_EQ(cache.get("20001", "10001", start), "member");
    cache.adminChanged("20001", "10001", "set", start);
    ASSERT_EQ(cache.get("20001", "10001", start), "admin");
    cache.forget("20001", "10001");
    ASSERT_EQ(cache.get("20001", "10001", start), "");

    // 通知认不出是谁（协议端给 0）时，整个群重新查，其他群不受影响。
    cache.put("20001", "10001", "admin", start);
    cache.put("20002", "10001", "owner", start);
    cache.adminChanged("20001", "0", "unset", start);
    ASSERT_EQ(cache.get("20001", "10001", start), "");
    ASSERT_EQ(cache.get("20002", "10001", start), "owner");
}

TEST(SenderRole, MemberListCorrectsKnownRolesWithoutStoringEveryone) {
    RoleCache cache;
    cache.put("20001", "10001", "admin");
    cache.putList("20001", json::array({{{"user_id", 10001}, {"role", "member"}}, {{"user_id", 10002}, {"role", "owner"}},
                                         {{"user_id", 10003}, {"role", "member"}}, {{"user_id", 10004}}, "bad"}));
    ASSERT_EQ(cache.get("20001", "10001"), "member");
    ASSERT_EQ(cache.get("20001", "10002"), "owner");
    ASSERT_EQ(cache.get("20001", "10003"), "");
    ASSERT_EQ(cache.get("20001", "10004"), "");
}

TEST(SenderRole, QueriedRoleOnlyAcceptsTheRequestedMember) {
    using onebot_members::queriedRole;
    const json ok = {{"status", "ok"}, {"retcode", 0}, {"data", {{"group_id", 20001}, {"user_id", 10001}, {"role", "admin"}}}};
    ASSERT_EQ(queriedRole(ok, "20001", "10001"), "admin");
    ASSERT_EQ(queriedRole(ok, "20001", "10002"), "");
    ASSERT_EQ(queriedRole(ok, "20002", "10001"), "");
    ASSERT_EQ(queriedRole(json{{"status", "failed"}, {"retcode", 1404}, {"data", nullptr}}, "20001", "10001"), "");
    ASSERT_EQ(queriedRole(json(), "20001", "10001"), "");
}

TEST(SenderRole, OnlyCommandsThatMayCheckTheRoleWaitForIt) {
    RoleFixture f;
    for (const char* text : {".bot on", ".bot off", ".group", ".welcome 你好", ".setcoc 2", ".reply off", ".rpmode",
                             ".log new", ".jrrp off", ".me off", ".help off", ".coc7r reassure", ".rules set", ".插件指令"})
        if (!f.needs(text)) throw std::runtime_error(std::string("should ask for the role: ") + text);
    for (const char* text : {"今天天气不错", "……", "...", ".r d6", ".rd6", ".ra侦查50", ".rh", ".st侦查50", ".nn 希亚", ".sc1/1d6",
                             ".coc5", ".dnd", ".jrrp", ".me 挥了挥手", ".help", ".pc list", ".en侦查", ".draw 塔罗"})
        if (f.needs(text)) throw std::runtime_error(std::string("should not ask for the role: ") + text);
}

TEST(SenderRole, KnownRoleBotTargetsAndUnavailablePlatformsSkipTheLookup) {
    RoleFixture f;
    ASSERT_TRUE(f.needs(".bot on"));
    f.msg.atList = {"9000"};
    ASSERT_TRUE(f.needs(".bot on"));
    f.msg.atList = {"8000"};                         // @ 的是别人的骰娘
    ASSERT_FALSE(f.needs(".bot on"));
    f.msg.atList.clear();
    f.msg.extra["role"] = "member";
    ASSERT_FALSE(f.needs(".bot on"));
    f.msg.extra["role"] = "";
    f.adapter->canQuery = false;
    ASSERT_FALSE(f.needs(".bot on"));
    f.adapter->canQuery = true;
    f.msg.type = MessageType::kPrivate;
    ASSERT_FALSE(f.needs(".bot on"));
}

TEST(SenderRole, MentionPositionDoesNotChangePermission) {
    RoleFixture f;
    f.setting("enabled", "1");
    f.msg.atList = {"9000"};                         // 适配器已把 @ 移出正文，写在前后是同一条消息
    f.msg.content = ".bot off";
    const auto denied = f.router.handleMessage(f.msg, Locale::kZhHans);
    ASSERT_EQ(denied, f.i18n.tr(Locale::kZhHans, "gate.no_perm"));
    f.msg.extra["role"] = "admin";                   // 查明之后
    const auto allowed = f.router.handleMessage(f.msg, Locale::kZhHans);
    ASSERT_TRUE(!allowed.empty() && allowed != denied);
}

TEST(SenderRole, AutoModerationSparesAdminsAndDoesNotQueryEveryMessage) {
    RoleFixture f;
    f.msg.content = f.msg.rawContent = "普通聊天";
    ASSERT_EQ(f.router.applyGroupAutoModeration(f.msg), "");
    ASSERT_EQ(f.adapter->refreshes, 0);              // 没有关键字，不为核对身份去查平台
    f.setting("autoMute", "广告");
    ASSERT_FALSE(f.needs("普通聊天"));
    ASSERT_TRUE(f.needs("这是广告"));                 // 命中关键字：先查明身份
    f.msg.extra["role"] = "admin";
    ASSERT_EQ(f.router.applyGroupAutoModeration(f.msg), "");
    f.msg.extra["role"] = "member";
    ASSERT_EQ(f.router.applyGroupAutoModeration(f.msg), "mute");
    f.setting("autoKick", "这是");
    ASSERT_EQ(f.router.applyGroupAutoModeration(f.msg), "kick");   // 两者都命中时踢出优先
    ASSERT_EQ(f.adapter->banned.size(), 1u);
    ASSERT_EQ(f.adapter->kicked.size(), 1u);
}
