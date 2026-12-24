// 云黑同步：撤销一条记录时，同一对象若另有生效记录，不能跟着解除拉黑。
#include "test_framework.h"
#include "../src/service/cloudban_service.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using CbJson = nlohmann::json;
constexpr const char* kUser = "10001";

CbJson active(long long id, int danger, const char* why, const char* type = "user", const char* target = kUser) {
    return {{"id", id}, {"target_type", type}, {"target_id", target}, {"ban_type", "spam"},
            {"danger", danger}, {"reason", why}, {"status", "active"}};
}
CbJson revoked(long long id) { return {{"id", id}, {"status", "revoked"}}; }
std::string mark(long long id) { return dice::cloudban::entryPrefix(id) + " spam "; }

struct CloudbanFixture {
    std::filesystem::path root = std::filesystem::temp_directory_path()
        / ("dice_next_cloudban_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    dice::ConfigManager cfg{(root / "config").string()};
    std::vector<dice::BanlistRow> rows;
    CbJson feed = CbJson::array(), listed = CbJson::array();
    int checkStatus = 200, checks = 0;
    std::string lastCheck;
    dice::cloudban::CloudbanService& service = dice::cloudban::CloudbanService::instance();

    CloudbanFixture() {
        if (!cfg.load()) throw std::runtime_error("cannot create configuration");
        cfg.set<bool>("dice/cloudban_enabled", true);
        service.init(&cfg,
            [this](int t, int l, const std::string& id) { return find(t, l, id) != rows.end(); },
            [this](int t, int l, const std::string& id, const std::string& why) {
                if (find(t, l, id) != rows.end()) return;   // 与 banlistAdd 一致：已有则不覆盖
                dice::BanlistRow row;
                row.targetType = t; row.listType = l; row.targetId = id; row.reason = why;
                rows.push_back(row);
            },
            [this](int t, int l, const std::string& id) {
                auto it = find(t, l, id);
                if (it == rows.end()) return false;
                rows.erase(it);
                return true;
            },
            [this] { return rows; });
        service.setHttpGet([this](const std::string& url, int, int& status) {
            if (url.find("/api/v1/check?") != std::string::npos) {
                ++checks;
                lastCheck = url.substr(url.find('?') + 1);
                status = checkStatus;
                return CbJson{{"listed", !listed.empty()}, {"entries", listed}}.dump();
            }
            status = 200;
            return CbJson{{"server_time", "2026-12-24T00:00:00Z"}, {"total", feed.size()}, {"entries", feed}}.dump();
        });
    }
    ~CloudbanFixture() { std::error_code ec; std::filesystem::remove_all(root, ec); }

    std::vector<dice::BanlistRow>::iterator find(int t, int l, const std::string& id) {
        return std::find_if(rows.begin(), rows.end(), [&](const dice::BanlistRow& r) {
            return r.targetType == t && r.listType == l && r.targetId == id;
        });
    }
    // 逐条追加：单元素的 {x} 直接给 json 会变成 x 本身而不是数组
    dice::cloudban::SyncResult sync(std::initializer_list<CbJson> entries) {
        feed = CbJson::array();
        for (const auto& entry : entries) feed.push_back(entry);
        return service.syncNow(true);
    }
    std::string cursor() { return cfg.get<std::string>("dice/cloudban_cursor", std::string()); }
};

TEST(Cloudban, RevokedReportKeepsTargetBannedByAnotherReport) {
    CloudbanFixture f;
    auto r = f.sync({active(1, 2, "A"), active(2, 2, "B"), active(3, 3, "C")});
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(r.added, 1);
    ASSERT_EQ(f.rows.at(0).reason, mark(1) + "A");
    ASSERT_EQ(f.checks, 0);

    f.listed = {active(2, 2, "B"), active(3, 3, "C")};
    r = f.sync({revoked(1)});
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(r.removed, 0);
    ASSERT_EQ(f.lastCheck, std::string("target_type=user&target_id=10001"));
    ASSERT_EQ(f.rows.size(), size_t(1));
    ASSERT_EQ(f.rows.at(0).reason, mark(3) + "C");   // 改记危险等级最高的一条

    // 改记之后，最后一条也撤销时才真正解除
    f.listed = CbJson::array();
    r = f.sync({revoked(2), revoked(3)});
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(r.removed, 1);
    ASSERT_TRUE(f.rows.empty());
}

TEST(Cloudban, RevokedReportLiftsBanWhenNothingElseQualifies) {
    CloudbanFixture f;
    f.sync({active(5, 2, "A", "group", "20001")});
    ASSERT_EQ(f.rows.at(0).targetType, 1);
    f.listed = {active(5, 2, "A", "group", "20001"), active(6, 1, "B", "group", "20001")};   // 自身残留与低于门槛的都不算
    const auto r = f.sync({revoked(5)});
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(r.removed, 1);
    ASSERT_EQ(f.lastCheck, std::string("target_type=group&target_id=20001"));
    ASSERT_TRUE(f.rows.empty());
}

TEST(Cloudban, FailedVerificationKeepsBanAndRetriesNextRound) {
    CloudbanFixture f;
    f.sync({active(1, 2, "A"), active(4, 2, "D", "user", "10004")});
    f.cfg.set<std::string>("dice/cloudban_cursor", "before");
    f.checkStatus = 503;
    auto r = f.sync({revoked(1), revoked(4), active(9, 2, "E", "user", "10009")});
    ASSERT_FALSE(r.ok);
    ASSERT_FALSE(r.error.empty());
    ASSERT_EQ(f.checks, 1);                 // 失败一次后不再逐条等超时
    ASSERT_EQ(f.rows.size(), size_t(3));    // 原有两条保留，其余记录照常并入
    ASSERT_EQ(f.cursor(), std::string("before"));

    f.checkStatus = 200;
    r = f.sync({revoked(1), revoked(4)});
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(r.removed, 2);
    ASSERT_EQ(f.rows.size(), size_t(1));
    ASSERT_EQ(f.cursor(), std::string("2026-12-24T00:00:00Z"));
}

TEST(Cloudban, ServerWithoutCheckEndpointStillLiftsBan) {
    CloudbanFixture f;
    f.sync({active(1, 2, "A")});
    f.checkStatus = 404;
    const auto r = f.sync({revoked(1)});
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(r.removed, 1);
    ASSERT_TRUE(f.rows.empty());
}

TEST(Cloudban, RevocationNeverTouchesOwnerEntries) {
    CloudbanFixture f;
    dice::BanlistRow own;
    own.targetId = kUser; own.reason = "手动";
    f.rows.push_back(own);
    f.sync({active(1, 3, "A")});
    const auto r = f.sync({revoked(1), revoked(77)});
    ASSERT_TRUE(r.ok);
    ASSERT_EQ(f.checks, 0);                 // 本地没有对应条目时不发核对请求
    ASSERT_EQ(f.rows.size(), size_t(1));
    ASSERT_EQ(f.rows.at(0).reason, std::string("手动"));
}
}
