// 面板日志预览的数据：字段、图片地址、只取新消息，以及跨群团务的合并顺序。

#include "test_framework.h"
#include "../src/service/log_preview.h"

#include <chrono>
#include <filesystem>

using namespace dice;
namespace fs = std::filesystem;

namespace {

struct PreviewDb {
    fs::path root;
    Database db;
    PreviewDb() {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        root = fs::temp_directory_path() / ("dice_next_log_preview_" + std::to_string(nonce));
        fs::create_directories(root);
        db.open((root / "dice.db").string());
    }
    ~PreviewDb() {
        image_resources::setDefault(nullptr);
        db.close();
        std::error_code ec;
        fs::remove_all(root, ec);
    }
    auto& logs() { return *db.getLogStorage(); }
    int add(int logId, const std::string& user, const std::string& content, const std::string& at) {
        GameLogMessageRow row;
        row.logId = logId; row.sender = "希亚"; row.userId = user; row.content = content; row.createdAt = at;
        return logs().insert(row);
    }
};

std::string shown(const std::string& content, const std::string& images) {
    GameLogMessageRow row;
    row.content = content; row.images = images;
    return log_preview::content(row);
}

} // namespace

TEST(LogPreview, ItemsUseTheSameFieldsAsTheLogSite) {
    PreviewDb t;
    GameLogMessageRow roll;
    roll.logId = 1; roll.sender = "骰娘"; roll.userId = "20002"; roll.content = "侦查 35/60 成功";
    roll.createdAt = "2026-12-28T04:00:00";
    const int id = t.logs().insert(roll);
    const auto items = log_preview::items(t.logs(), {1}, 0, {"20002"});
    ASSERT_EQ(items.size(), 1u);
    ASSERT_EQ(items[0]["id"], id);
    ASSERT_EQ(items[0]["nickname"], "骰娘");
    ASSERT_EQ(items[0]["IMUserId"], "QQ:20002");
    ASSERT_EQ(items[0]["message"], "侦查 35/60 成功");
    ASSERT_EQ(items[0]["time"], 1798430400);   // 存的是 UTC，不受服务器时区影响
    ASSERT_TRUE(items[0]["isDice"].get<bool>());
}

TEST(LogPreview, AfterReturnsOnlyNewMessagesAndSummaryRevealsRemovals) {
    PreviewDb t;
    t.add(1, "10001", "第一句", "2026-12-28T04:00:00");
    const int second = t.add(1, "10001", "第二句", "2026-12-28T04:00:01");
    t.add(2, "10001", "别的日志", "2026-12-28T04:00:02");
    const int third = t.add(1, "10001", "第三句", "2026-12-28T04:00:03");
    const auto fresh = log_preview::items(t.logs(), {1}, second, {});
    ASSERT_EQ(fresh.size(), 1u);
    ASSERT_EQ(fresh[0]["message"], "第三句");
    auto summary = log_preview::summary(t.logs(), {1});
    ASSERT_EQ(summary["total"], 3);
    ASSERT_EQ(summary["lastId"], third);
    t.logs().remove<GameLogMessageRow>(second);
    ASSERT_EQ(log_preview::summary(t.logs(), {1})["total"], 2);
    summary = log_preview::summary(t.logs(), {99});
    ASSERT_EQ(summary["total"], 0);
    ASSERT_EQ(summary["lastId"], 0);
}

TEST(LogPreview, SessionLogsAreMergedByTimeWithTheirScene) {
    PreviewDb t;
    t.add(1, "10001", "大厅先说", "2026-12-28T04:00:00");
    t.add(1, "10001", "大厅后说", "2026-12-28T04:00:09");
    t.add(2, "10002", "密室里说", "2026-12-28T04:00:05");
    const auto items = log_preview::items(t.logs(), {1, 2}, 0, {}, {{1, "大厅"}, {2, "密室"}});
    ASSERT_EQ(items.size(), 3u);
    ASSERT_EQ(items[0]["message"], "〔场景：大厅〕\n大厅先说");
    ASSERT_EQ(items[1]["message"], "〔场景：密室〕\n密室里说");
    ASSERT_EQ(items[2]["message"], "〔场景：大厅〕\n大厅后说");
}

TEST(LogPreview, RemoteImagesKeepTheirAddressAndSavedCopiesComeFirst) {
    ASSERT_EQ(shown("看图[图片]结束", R"(["https://example.com/a.png?x=1&y=2"])"),
        "看图[CQ:image,file=https://example.com/a.png?x=1&amp;y=2]结束");
    ASSERT_EQ(shown("[CQ:image,file=https://example.com/a.png]", ""), "[CQ:image,file=https://example.com/a.png]");
    // 开启「保存日志图片」后，正文是会过期的平台地址，images 列是本机文件。
    ASSERT_EQ(shown("[CQ:image,file=https://example.com/a.png]", R"(["log1_a b.png"])"),
        "[图:/api/logs/images/log1_a%20b.png]");
    ASSERT_EQ(shown("[图片]", R"(["data/assets/map.png"])"), "[图:/api/assets/map.png]");
    ASSERT_EQ(shown("[图片][图片]", R"(["", "log1_b.png"])"), "[图片][图:/api/logs/images/log1_b.png]");
    ASSERT_EQ(shown("[图片]", "不是 JSON"), "[图片]");
}

TEST(LogPreview, TextTypedByPlayersCannotPointAtArbitraryFiles) {
    ASSERT_EQ(shown("[图:../../config.json]", ""), "[图片]");
    ASSERT_EQ(shown("[img,file=C:/Windows/win.ini]", ""), "[图片]");
}

TEST(LogPreview, ManagedImagesAreReadThroughThePanel) {
    PreviewDb t;
    auto service = std::make_shared<image_resources::Service>(t.root / "data");
    service->upload("reply", "图.png", std::string("\x89PNG\r\n\x1a\n", 8) + "fixture");
    image_resources::setDefault(service);
    ASSERT_EQ(shown("[img,file=data/images/reply/图.png]", R"(["data/images/reply/图.png"])"),
        "[图:/api/resources/images/content?id=data%2Fimages%2Freply%2F%E5%9B%BE.png]");
}
