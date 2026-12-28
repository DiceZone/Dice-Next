#pragma once
// 指令对照测试共用的环境：一个可以下指令的群，附假的平台适配器。

#include "test_framework.h"
#include "core/command_router.h"
#include "core/deck/card_deck.h"
#include "storage/group_account_settings.h"

#include <chrono>
#include <ctime>
#include <filesystem>
#include <fstream>

using namespace dice;

namespace {

struct ParityDir {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("dicenext-legacy-parity-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ParityDir() { if (!std::filesystem::create_directory(path)) throw std::runtime_error("cannot create test directory"); }
    ~ParityDir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
};

class ParityAdapter final : public IAdapter {
public:
    std::string role = "admin";
    std::set<std::string> admins;
    std::vector<std::string> actions;   // 发往平台的每个动作
    std::set<std::string> unknown;      // 还没有取得身份的成员
    bool knowsMemberRole(const std::string&, const std::string& user) const override { return !unknown.count(user); }
    std::string id() const override { return "parity"; }
    std::string name() const override { return id(); }
    std::string platform() const override { return "onebot_v11"; }
    std::string version() const override { return "test"; }
    bool configure(const json&) override { return true; }
    bool start() override { return true; }
    void stop() override {}
    bool isConnected() const override { return true; }
    std::string lastError() const override { return {}; }
    void sendMessage(const Message& m) override { actions.push_back((m.type == MessageType::kPrivate ? "qq " : "group ") + m.targetId + " " + m.content); }
    void sendReply(const Message&, const std::string&) override {}
    void onMessage(MessageCallback) override {}
    std::string getLoginId() const override { return "9005080"; }
    std::string getLoginName() const override { return "骰娘"; }
    std::string getGroupName(const std::string& group) const override { return "群" + group; }
    std::vector<std::string> getGroupMemberList(const std::string&) const override { return {}; }
    bool isGroupAdmin(const std::string&, const std::string& user) const override { return admins.count(user) != 0; }
    bool isGroupOwner(const std::string&, const std::string&) const override { return false; }
    std::string getSelfRole(const std::string& group) const override { return group == "20002" ? "member" : role; }
    bool supportsGroupLeave() const override { return true; }
    std::vector<std::pair<std::string, std::string>> getGroupList() const override { return {{"20001", "甲"}, {"20002", "乙"}, {"20003", "丙"}}; }
    int getGroupMemberCount(const std::string& group) const override { return group == "20002" ? 300 : 10; }
    json capabilities() const override { return {{"ban", true}, {"kick", true}}; }
    void setGroupKick(const std::string& g, const std::string& u) override { actions.push_back("kick " + g + " " + u); }
    void setGroupBan(const std::string& g, const std::string& u, int s) override { actions.push_back("ban " + g + " " + u + " " + std::to_string(s)); }
    void setGroupCard(const std::string& g, const std::string& u, const std::string& t) override { actions.push_back("card " + g + " " + u + " " + t); }
    void setGroupSpecialTitle(const std::string& g, const std::string& u, const std::string& t) override { actions.push_back("title " + g + " " + u + " " + t); }
    bool setGroupWholeBan(const std::string& g, bool on) override { actions.push_back("whole " + g + (on ? " on" : " off")); return true; }
};

struct ParityFixture {
    ParityDir dir;
    Database db;
    ConfigManager cfg{u8str(dir.path / "config")};
    DiceEngine engine{cfg};
    I18n i18n{u8str(std::filesystem::path(__FILE__).parent_path().parent_path() / "i18n")};
    LocaleResolver resolver{db, cfg};
    CharacterCardStore cards{db};
    CardDeck deck;
    AdapterManager adapters{db};
    CommandRouter router{db, cfg, engine, i18n, resolver, cards, deck, adapters};
    std::unique_ptr<ReplyManager> replies;
    std::shared_ptr<ParityAdapter> adapter = std::make_shared<ParityAdapter>();
    std::map<std::pair<std::string, std::string>, std::string> conf;
    Message msg;

    ParityFixture() {
        if (!db.open(u8str(dir.path / "test.db")) || !i18n.load()) throw std::runtime_error("cannot prepare the parity fixture");
        cfg.resetDefault();
        replies = std::make_unique<ReplyManager>(db, cfg);
        router.setReplyManager(replies.get());
        adapters.registerAdapter(adapter);
        router.setGameConf({
            [this](const auto& scope, const auto& key) { const auto it = conf.find({scope, key}); return it == conf.end() ? std::string() : it->second; },
            [this](const auto& scope, const auto& key, const auto& value) { if (value.empty()) conf.erase({scope, key}); else conf[{scope, key}] = value; },
            [this](const auto& scope) { std::vector<std::pair<std::string, std::string>> values;
                for (const auto& [address, value] : conf) if (address.first == scope) values.emplace_back(address.second, value); return values; },
            [this](const auto& scope, const auto& key, const auto& value) { conf[{scope, key}] = value; return true; },
        });
        msg.platform = "onebot_v11"; msg.adapterId = "parity"; msg.selfId = "9005080";
        msg.senderId = "10001"; msg.senderName = "希亚"; msg.targetId = "20001"; msg.type = MessageType::kGroup;
        msg.extra = {{"role", "admin"}};
        i18n.setOverride(Locale::kZhHans, "dice.roll.result", "{res}|");
        i18n.setOverride(Locale::kZhHans, "dice.roll.result_reason", "{res}|{reason}");
        i18n.setOverride(Locale::kZhHans, "deck.result", "{res}");
        presence("20001"); presence("20002"); presence("20003");
    }
    void presence(const std::string& group, const std::string& key = "__presence", const std::string& value = "1") {
        setAccountGroupSetting(*db.getStorage(), "parity", "onebot_v11", group, group, key, value);
    }
    std::string run(const std::string& content, std::vector<std::string> at = {}) {
        msg.content = content; msg.atList = std::move(at);
        adapter->actions.clear();
        return router.handleMessage(msg, Locale::kZhHans);
    }
    /// 当前窗口里设过的称呼；没有设过时是平台昵称。
    std::string nickname() {
        namespace orm = sqlite_orm;
        const auto rows = db.getStorage()->get_all<UserSettingRow>(orm::where(orm::c(&UserSettingRow::userId) == msg.senderId
            and orm::c(&UserSettingRow::groupId) == msg.targetId and orm::c(&UserSettingRow::key) == std::string("nick")));
        return rows.empty() ? msg.senderName : rows.front().value;
    }
    std::string last() const { return adapter->actions.empty() ? std::string() : adapter->actions.back(); }
    void master(bool on = true) {
        cfg.set<json>("dice/masters", on ? json::array({{{"platform", "onebot_v11"}, {"adapter_id", "parity"}, {"id", msg.senderId}}}) : json::array());
    }
    void trust(int level) {
        PlayerProfileRow row; row.platform = "onebot_v11"; row.userId = msg.senderId; row.trustLevel = level;
        db.getStorage()->remove_all<PlayerProfileRow>(); db.getStorage()->insert(row);
    }
    std::string text(const std::string& key, const I18n::Args& args = {}) { return i18n.tr(Locale::kZhHans, key, args); }
};

bool has(const std::string& text, const std::string& part) {
    const bool found = text.find(part) != std::string::npos;
    if (!found) std::cout << "  missing 「" << part << "」 in: " << text << std::endl;
    return found;
}

} // namespace
