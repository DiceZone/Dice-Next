// ─── Diagnostics bundle ───────────────────────────────────────────────
// The bundle a user sends when something goes wrong: recent logs, warnings,
// raw adapter traffic and environment, never a password or token, and by
// default without QQ numbers or chat text.

#include "test_framework.h"
#include "../src/service/diagnostics_bundle.h"

#include <filesystem>
#include <fstream>
#include <string>

using namespace dice::diag;
namespace fs = std::filesystem;

namespace {

std::string zipEntry(const std::string& zip, const std::string& name) {
    mz_zip_archive archive;
    mz_zip_zero_struct(&archive);
    if (!mz_zip_reader_init_mem(&archive, zip.data(), zip.size(), 0)) return "<bad zip>";
    size_t size = 0;
    void* data = mz_zip_reader_extract_file_to_heap(&archive, name.c_str(), &size, 0);
    std::string out = data ? std::string(static_cast<const char*>(data), size) : "<missing>";
    mz_free(data);
    mz_zip_reader_end(&archive);
    return out;
}

fs::path scratch(const std::string& name) {
    auto dir = fs::temp_directory_path() / ("dicenext-diag-test-" + name);
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir / "app");
    return dir;
}

}  // namespace

TEST(DiagnosticsBundle, MaskerReplacesQqNumbersConsistently) {
    Masker masker(true, 42);
    const auto out = masker.numbers("群 测试(88001234) 希亞(10001) 又是(88001234) 端口 2026 年");
    ASSERT_TRUE(out.find("88001234") == std::string::npos);
    ASSERT_TRUE(out.find("10001") == std::string::npos);
    ASSERT_TRUE(out.find("2026") != std::string::npos);  // short numbers stay
    const auto token = masker.id("88001234");
    ASSERT_TRUE(out.find(token) != std::string::npos);
    ASSERT_TRUE(out.find(token) != out.rfind(token));
    ASSERT_EQ(Masker(false).numbers("12345678"), std::string("12345678"));
}

TEST(DiagnosticsBundle, ChatLinesKeepTheirShapeButNotTheirText) {
    Masker masker(true, 1);
    const auto in = masker.logLine(
        "[2026-12-21 10:00:00.000] [INFO] [消息] 收↩ [onebot_v11「骰娘」] [群 测试群(88001234)] 希亞(10001)：今晚的秘密劇情");
    ASSERT_TRUE(in.find("今晚的秘密劇情") == std::string::npos);
    ASSERT_TRUE(in.find("<已隐藏 7 字>") != std::string::npos);
    ASSERT_TRUE(in.find("收↩ [onebot_v11「骰娘」]") != std::string::npos);

    const auto out = masker.logLine(
        "[2026-12-21 10:00:01.000] [INFO] [消息] 发↪ [onebot_v11] [群 88001234] 骰娘：希亞 擲出 1D100=42；已提交发送，等待平台结果");
    ASSERT_TRUE(out.find("擲出") == std::string::npos);
    ASSERT_TRUE(out.find("；已提交发送，等待平台结果") != std::string::npos);
}

TEST(DiagnosticsBundle, EventsKeepImageCodesButHideTextAndIds) {
    Masker masker(true, 7);
    auto event = masker.event(nlohmann::json{
        {"post_type", "message"}, {"group_id", 88001234}, {"user_id", 10001},
        {"message", nlohmann::json::array({
            {{"type", "text"}, {"data", {{"text", "看這張圖"}}}},
            {{"type", "image"}, {"data", {{"file", "abc.image"}, {"url", "https://multimedia.nt.qq.com.cn/x"}}}}})},
        {"raw_message", "看這張圖[CQ:image,file=abc.image]"}});
    const auto text = event.dump();
    ASSERT_TRUE(text.find("看這張圖") == std::string::npos);
    ASSERT_TRUE(text.find("88001234") == std::string::npos);
    ASSERT_TRUE(text.find("multimedia.nt.qq.com.cn") != std::string::npos);
    ASSERT_TRUE(text.find("[CQ:image,file=abc.image]") != std::string::npos);
    ASSERT_EQ(event["post_type"].get<std::string>(), std::string("message"));
}

TEST(DiagnosticsBundle, SettingsNeverCarryTextValues) {
    const auto out = redactSettings(nlohmann::json{
        {"ai", {{"api_key", "sk-secret"}, {"enabled", true}, {"provider", "openai"}, {"max_tokens", 512}}},
        {"adapters", nlohmann::json::array({{{"token", "napcat-token"}, {"mode", "reverse_ws"}}})},
        {"webui", {{"password", "hunter2"}}}});
    const auto text = out.dump();
    ASSERT_TRUE(text.find("sk-secret") == std::string::npos);
    ASSERT_TRUE(text.find("napcat-token") == std::string::npos);
    ASSERT_TRUE(text.find("hunter2") == std::string::npos);
    ASSERT_TRUE(out["ai"]["enabled"].get<bool>());
    ASSERT_EQ(out["ai"]["max_tokens"].get<int>(), 512);
    ASSERT_EQ(out["ai"]["provider"].get<std::string>(), std::string("openai"));
    ASSERT_EQ(out["adapters"][0]["mode"].get<std::string>(), std::string("reverse_ws"));
}

TEST(DiagnosticsBundle, BundleCollectsRecentLogsProblemsAndTraffic) {
    const auto dir = scratch("bundle");
    {
        std::ofstream log(dir / "app" / "dice-1.log", std::ios::binary);
        log << "[2026-12-21 10:00:00.000] [INFO] [系统] 正在启动 Dice!Next。\n"
            << "[2026-12-21 10:00:01.000] [WARN] [适配器] 希亞的骰娘(10001) 连接中断\n";
    }
    { std::ofstream other(dir / "app" / "notes.txt"); other << "not a log"; }
    TrafficRing::instance().clear();
    TrafficRing::instance().add("opq-1", "in",
        R"({"post_type":"message","user_id":10001,"message":[{"type":"image","data":{"file":"base64://QUJDREVGR0hJSktMTU5PUFFSU1RVVldYWVo="}}]})");

    BundleInput input;
    input.summary = {{"version", "3.0.6"}};
    input.adapters = nlohmann::json::array({{{"id", "opq-1"}, {"type", "openopq"}, {"loginId", "10001"}}});
    input.settings = {{"respond_self", false}, {"token", "abc"}};
    input.logDir = dir / "app";
    input.crashDir = dir;
    const auto zip = buildBundle(input, {});

    const auto log = zipEntry(zip, "logs/dice-1.log");
    ASSERT_TRUE(log.find("正在启动 Dice!Next") != std::string::npos);
    ASSERT_TRUE(log.find("10001") == std::string::npos);
    ASSERT_EQ(zipEntry(zip, "logs/notes.txt"), std::string("<missing>"));
    ASSERT_TRUE(zipEntry(zip, "errors.txt").find("连接中断") != std::string::npos);
    const auto events = zipEntry(zip, "events.jsonl");
    ASSERT_TRUE(events.find("base64 chars") != std::string::npos);
    ASSERT_TRUE(events.find("QUJDREVG") == std::string::npos);
    ASSERT_TRUE(zipEntry(zip, "adapters.json").find("10001") == std::string::npos);
    ASSERT_TRUE(zipEntry(zip, "settings.json").find("\"abc\"") == std::string::npos);
    ASSERT_TRUE(zipEntry(zip, "summary.json").find("3.0.6") != std::string::npos);
    ASSERT_TRUE(zipEntry(zip, "README.txt").find("不包含：密码") != std::string::npos);

    TrafficRing::instance().clear();
    std::error_code ec;
    fs::remove_all(dir, ec);
}
