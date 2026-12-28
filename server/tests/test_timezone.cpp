// ─── Issue #16: 统一时区工具回归测试 ─────────────────────────
// 存储统一为 UTC；面向用户的展示/上传按 server/timezone_minutes 换算。

#include "test_framework.h"
#include "../src/common/utils.h"
#include "../src/service/log_service.h"
#include "../src/service/statistics_range.h"

#include <ctime>
#include <limits>

using namespace dice;

namespace {

struct TZGuard {
    explicit TZGuard(int minutes) { utils::setTimezoneOffset(minutes); }
    ~TZGuard() { utils::setTimezoneOffset((std::numeric_limits<int>::min)()); }
};

std::time_t epochOf(int y, int mo, int d, int h, int mi, int s) {
    std::tm tm{};
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d;
    tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = s;
#ifdef _WIN32
    return _mkgmtime(&tm);
#else
    return timegm(&tm);
#endif
}

}  // namespace

TEST(Timezone, ParseUtcIsoWithAndWithoutSuffix) {
    const std::time_t expected = epochOf(2026, 8, 6, 4, 5, 6);
    ASSERT_EQ(utils::parseIsoUtcToEpoch("2026-08-06T04:05:06"), expected);
    ASSERT_EQ(utils::parseIsoUtcToEpoch("2026-08-06T04:05:06Z"), expected);
    ASSERT_EQ(utils::parseIsoUtcToEpoch("2026-08-06T04:05:06.123Z"), expected);
    ASSERT_EQ(utils::parseIsoUtcToEpoch("not-a-time"), 0);
}

TEST(Timezone, FormatsInConfiguredOffset) {
    TZGuard guard(480);   // UTC+8
    const std::time_t t = epochOf(2026, 8, 6, 4, 0, 0);
    ASSERT_EQ(utils::formatTimeInTimezone(t, "%Y-%m-%d %H:%M"), std::string("2026-08-06 12:00"));
    ASSERT_EQ(utils::formatTimeInTimezone(t, "%Y-%m-%d"), std::string("2026-08-06"));
}

TEST(Timezone, FormatsInNegativeOffset) {
    TZGuard guard(-300);  // UTC-5
    const std::time_t t = epochOf(2026, 8, 6, 4, 0, 0);
    ASSERT_EQ(utils::formatTimeInTimezone(t, "%Y-%m-%d %H:%M"), std::string("2026-08-05 23:00"));
}

// 单份日志与跨群团务共用这两个函数：上传的是 UTC 时刻，与服务器和面板的时区无关；写成文字时才换算。
TEST(Timezone, UploadedLogTimesAreUtcAndExportedTextFollowsTheOffset) {
    TZGuard guard(540);   // UTC+9
    GameLogMessageRow message;
    message.sender = "希亚"; message.userId = "10001"; message.content = "开始"; message.createdAt = "2026-12-28T04:00:00";
    const std::time_t expected = epochOf(2026, 12, 28, 4, 0, 0);
    const auto item = logsvc::sealItem(7, message, "〔场景：大厅〕\n开始", "10001");
    ASSERT_EQ(item["id"], 7);
    ASSERT_EQ(item["time"].get<long long>(), static_cast<long long>(expected));
    ASSERT_EQ(item["message"], "〔场景：大厅〕\n开始");
    ASSERT_TRUE(item["isDice"].get<bool>());
    ASSERT_TRUE(item["commandInfo"].is_null());
    const auto row = logsvc::sealRow(7, message, "开始", "");
    ASSERT_EQ(row.time, static_cast<int64_t>(expected));
    ASSERT_EQ(row.imUserId, "QQ:10001");
    ASSERT_FALSE(row.isDice);
    ASSERT_EQ(logsvc::slashTime(message.createdAt), "2026/12/28 13:00:00");
}

TEST(StatisticsRange, ServerMidnightYesterdayAndLeapDay) {
    const auto now = std::chrono::system_clock::from_time_t(epochOf(2024, 2, 29, 18, 0, 0));
    const auto yesterday = statistics::dateRange("", "yesterday", "", "", now, 480);
    ASSERT_EQ(yesterday.dates.size(), size_t(1));
    ASSERT_EQ(yesterday.dates.front(), std::string("2024-02-29"));
    ASSERT_EQ(yesterday.sampleFrom, std::string("2024-02-28T16:00:00Z"));
    ASSERT_EQ(yesterday.sampleUntil, std::string("2024-02-29T16:00:00Z"));
    const auto range = statistics::dateRange("", "", "2024-02-28", "2024-03-01", now, 480);
    ASSERT_EQ(range.dates.size(), size_t(3));
    ASSERT_TRUE(range.dates == statistics::dateRange("3", "", "", "", now, 480).dates);
    for (const auto& start : {"2024-02-30", "2024-03-02", "2020-01-01", ""}) {
        bool rejected = false;
        try { statistics::dateRange("", "", start, "2024-03-01", now, 480); }
        catch (const std::invalid_argument&) { rejected = true; }
        ASSERT_TRUE(rejected);
    }
}
