#include <set>
#include "test_framework.h"
#include <limits>
#include <chrono>
#include <filesystem>
#include <memory>
#include "../src/adapter/qq_official_adapter.h"
#include "../src/adapter/adapter_manager.h"
#include "../src/storage/group_account_settings.h"
#include "../src/service/image_resource_service.h"

using namespace dice;

TEST(QQOfficialAdapter, IncomingFacesKeepImageReferencesAndReadableContent) {
    QQOfficialAdapter adapter("face-test");
    Message received;
    int calls = 0;
    adapter.onMessage([&](const Message& msg) { received = msg; ++calls; });
    const std::string builtIn = "<faceType=1,faceId=\"424\",ext=\"eyJ0ZXh0Ijoi57ut5qCH6K+GIn0=\">";
    const std::string custom = "<faceType=6,faceId=\"0\",ext=\"eyJ0ZXh0IjoiIn0=\">";
    adapter.dispatchForTest("GROUP_MESSAGE_CREATE", {
        {"id", "message-1"}, {"group_openid", "group-1"},
        {"author", {{"member_openid", "user-1"}}},
        {"content", "前" + builtIn + "中" + custom + "后"},
        {"attachments", json::array({{{"url", "//example.test/emoji.gif?x=1&y=2"},
                                      {"content_type", "image/gif"}}})}
    });
    ASSERT_EQ(calls, 1);
    ASSERT_EQ(received.content, "前中后");
    ASSERT_EQ(received.displayContent, "前[表情]中[图片]后");
    ASSERT_EQ(received.rawContent, "前[CQ:face,id=424]中[CQ:image,file=https://example.test/emoji.gif?x=1&amp;y=2]后");
    ASSERT_EQ(received.extra["attachments"].size(), size_t(1));
}

TEST(QQOfficialAdapter, MultipleCustomFacesAndOrdinaryImagesAreNotDuplicated) {
    const std::string custom = "<faceType=6,faceId=\"0\",ext=\"eyJ0ZXh0IjoiIn0=\">";
    const auto result = qqmsg::normalizeIncoming("前" + custom + "中" + custom + "后",
        json::array({{{"url", "example.test/first.gif"}, {"content_type", "image/gif"}},
                     {{"url", "https://example.test/second.png"}, {"content_type", "image/png"}},
                     {{"url", "https://example.test/photo.jpg"}, {"content_type", "image/jpeg"}},
                     {{"url", "https://example.test/readme.txt"}, {"content_type", "text/plain"}}}));
    ASSERT_EQ(result.command, "前中后");
    ASSERT_EQ(result.display, "前[图片]中[图片]后\n[图片]");
    ASSERT_EQ(result.raw, "前[CQ:image,file=https://example.test/first.gif]中[CQ:image,file=https://example.test/second.png]后\n[CQ:image,file=https://example.test/photo.jpg]");
    const auto imageOnly = qqmsg::normalizeIncoming("", json::array({{{"url", "https://example.test/only.png"}}}));
    ASSERT_EQ(imageOnly.display, "[图片]");
    ASSERT_EQ(imageOnly.raw, "[CQ:image,file=https://example.test/only.png]");
    ASSERT_TRUE(imageOnly.command.empty());
}

TEST(QQOfficialAdapter, FaceExtUrlsAreValidatedWithoutGuessingFromIds) {
    const std::string url = "https://example.test/emoji.gif?x=1,2&y=[3]";
    const auto ext = drogon::utils::base64Encode(json{{"url", url}}.dump());
    const auto result = qqmsg::normalizeIncoming("<faceType=6,faceId=\"0\",ext=\"" + ext + "\">", json::array({{{"url", url}}}));
    ASSERT_EQ(result.raw, "[CQ:image,file=https://example.test/emoji.gif?x=1&#44;2&amp;y=&#91;3&#93;]");
    ASSERT_EQ(result.display, "[图片]");
    for (const auto& invalid : {"file://C:/private.png", "javascript:alert(1)", "data:image/png;base64,private", "https://example.test/x\nheader"}) {
        const auto bad = drogon::utils::base64Encode(json{{"url", invalid}}.dump());
        ASSERT_EQ(qqmsg::normalizeIncoming("<faceType=6,faceId=\"0\",ext=\"" + bad + "\">", json::array()).raw, "[图片]");
    }
    ASSERT_EQ(qqmsg::normalizeIncoming("<faceType=6,faceId=\"0\",ext=\"bad\">", json::array()).raw, "[图片]");
    for (const auto& literal : {"<调查员>", "<@123>", "<faceType=6oops,faceId=\"0\">", "<faceType=6,faceId=\"0\"", "<faceType=7,faceId=\"1\">"}) {
        ASSERT_EQ(qqmsg::normalizeIncoming(literal, json::array()).raw, std::string(literal));
        ASSERT_EQ(qqmsg::normalizeLogFaces(literal), std::string(literal));
    }
}

TEST(QQOfficialAdapter, QrSessionIdsAreSingleUrlPathSegments) {
    std::set<std::string> seen;
    for (int i = 0; i < 256; ++i) {
        const auto sid = QQOfficialAdapter::qrSessionIdForTest();
        ASSERT_EQ(sid.size(), size_t(36));
        for (char c : sid) ASSERT_TRUE((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'));
        seen.insert(sid);
    }
    ASSERT_EQ(seen.size(), size_t(256));
}

TEST(QQOfficialAdapter, BuildsQueryStringForGetEndpoints) {
    // 官方 GET 接口（分页游标等）只读查询串，不读请求体。
    const std::string query = QQOfficialAdapter::queryStringForTest(
        json{{"cursor", "abc"}, {"limit", 30}});
    ASSERT_EQ(query, std::string("cursor=abc&limit=30"));

    // 布尔要写成 true/false，不是 1/0。
    ASSERT_EQ(QQOfficialAdapter::queryStringForTest(json{{"flag", true}}), std::string("flag=true"));

    // 对象与数组无法出现在查询串里，跳过而不是塞一段 JSON 进去。
    ASSERT_EQ(QQOfficialAdapter::queryStringForTest(
        json{{"a", "1"}, {"nested", json::object()}, {"list", json::array({1, 2})}}),
        std::string("a=1"));

    ASSERT_EQ(QQOfficialAdapter::queryStringForTest(json::object()), std::string());
}

TEST(QQOfficialAdapter, PercentEncodesQueryValues) {
    ASSERT_EQ(QQOfficialAdapter::urlEncodeForTest("a b"), std::string("a%20b"));
    ASSERT_EQ(QQOfficialAdapter::urlEncodeForTest("a&b=c"), std::string("a%26b%3Dc"));
    // 未保留字符必须原样留下，否则 openid 会被改写。
    ASSERT_EQ(QQOfficialAdapter::urlEncodeForTest("A1b2-_.~"), std::string("A1b2-_.~"));
}

TEST(QQOfficialAdapter, MapsExtensionsToOfficialFileTypes) {
    ASSERT_EQ(QQOfficialAdapter::fileTypeForTest(1, "a.png"), 1);
    ASSERT_EQ(QQOfficialAdapter::fileTypeForTest(1, "a.JPG"), 1);
    ASSERT_EQ(QQOfficialAdapter::fileTypeForTest(2, "a.mp4"), 2);
    ASSERT_EQ(QQOfficialAdapter::fileTypeForTest(3, "a.silk"), 3);
    // 官方只认 png/jpg、mp4、silk；其余一律降级成文件类型，而不是报错丢弃。
    ASSERT_EQ(QQOfficialAdapter::fileTypeForTest(1, "a.gif"), 4);
    ASSERT_EQ(QQOfficialAdapter::fileTypeForTest(1, "a.webp"), 4);
    ASSERT_EQ(QQOfficialAdapter::fileTypeForTest(1, "a.psd"), 4);
    ASSERT_EQ(QQOfficialAdapter::fileTypeForTest(2, "a.mkv"), 4);
    ASSERT_EQ(QQOfficialAdapter::fileTypeForTest(4, "a.zip"), 4);
}

TEST(QQOfficialAdapter, SanitisesMediaFileNames) {
    // 无后缀时补该类型的默认后缀，否则官方按后缀判类型会失败。
    ASSERT_EQ(QQOfficialAdapter::mediaFileNameForTest("", 1, "data/assets/abc"), std::string("abc.png"));
    ASSERT_EQ(QQOfficialAdapter::mediaFileNameForTest("", 2, "data/assets/clip"), std::string("clip.mp4"));
    // 路径分隔符与保留字符会被换掉，避免拼出非法文件名。
    ASSERT_EQ(QQOfficialAdapter::mediaFileNameForTest("a/b:c.png", 1, ""), std::string("a_b_c.png"));
    // 显式文件名优先于路径 basename。
    ASSERT_EQ(QQOfficialAdapter::mediaFileNameForTest("report.pdf", 4, "data/assets/xyz"), std::string("report.pdf"));
}

TEST(QQOfficialAdapter, SplitsMediaCodesAndKeepsUnsendableOnes) {
    const json parts = QQOfficialAdapter::splitMediaForTest(
        "before[CQ:image,file=https://example.test/a.png]middle"
        "[file,url=https://example.test/b.pdf,name=b.pdf]after");
    ASSERT_EQ(parts["text"].get<std::string>(), std::string("beforemiddleafter"));
    ASSERT_EQ(parts["media"].size(), static_cast<size_t>(2));
    ASSERT_EQ(parts["media"][0]["kind"].get<int>(), 1);
    ASSERT_EQ(parts["media"][0]["ref"].get<std::string>(), std::string("https://example.test/a.png"));
    ASSERT_EQ(parts["media"][1]["kind"].get<int>(), 4);
    ASSERT_EQ(parts["media"][1]["name"].get<std::string>(), std::string("b.pdf"));

    // 没有实体引用的码（入站群文件记录）发不出去，原样留在文本里而不是吞掉。
    const json kept = QQOfficialAdapter::splitMediaForTest("x[CQ:file,name=doc.txt,id=42]y");
    ASSERT_EQ(kept["media"].size(), static_cast<size_t>(0));
    ASSERT_EQ(kept["text"].get<std::string>(), std::string("x[CQ:file,name=doc.txt,id=42]y"));

    const json deck = QQOfficialAdapter::splitMediaForTest("[img,file=data/images/TAROT/a17.jpg]大吉");
    ASSERT_EQ(deck["text"].get<std::string>(), std::string("大吉"));
    ASSERT_EQ(deck["media"].size(), static_cast<size_t>(1));
    ASSERT_EQ(deck["media"][0]["kind"].get<int>(), 1);
    ASSERT_EQ(deck["media"][0]["ref"].get<std::string>(), std::string("data/images/TAROT/a17.jpg"));
}

TEST(QQOfficialAdapter, MixesLeftoverTextIntoFirstImageCaption) {
    const json deck = QQOfficialAdapter::mixedMediaForTest("[img,file=data/images/TAROT/a17.jpg]大吉");
    ASSERT_EQ(deck["text"].get<std::string>(), std::string());
    ASSERT_EQ(deck["media"].size(), static_cast<size_t>(1));
    ASSERT_EQ(deck["media"][0]["kind"].get<int>(), 1);
    ASSERT_EQ(deck["media"][0]["caption"].get<std::string>(), std::string("大吉"));

    const json before = QQOfficialAdapter::mixedMediaForTest("抽到：[img,file=data/images/deck/test-deck.json/b1.jpg]");
    ASSERT_EQ(before["text"].get<std::string>(), std::string());
    ASSERT_EQ(before["media"][0]["caption"].get<std::string>(), std::string("抽到："));

    const json two = QQOfficialAdapter::mixedMediaForTest(
        "前[img,file=a.jpg]中[img,file=b.jpg]后");
    ASSERT_EQ(two["text"].get<std::string>(), std::string());
    ASSERT_EQ(two["media"].size(), static_cast<size_t>(2));
    ASSERT_EQ(two["media"][0]["caption"].get<std::string>(), std::string("前中后"));
    ASSERT_EQ(two["media"][1]["caption"].get<std::string>(), std::string());

    const json video = QQOfficialAdapter::mixedMediaForTest(
        "[video,url=https://example.test/a.mp4]说明");
    ASSERT_EQ(video["text"].get<std::string>(), std::string("说明"));
    ASSERT_EQ(video["media"].size(), static_cast<size_t>(1));
    ASSERT_EQ(video["media"][0]["kind"].get<int>(), 2);
    ASSERT_EQ(video["media"][0]["caption"].get<std::string>(), std::string());

    const json md = QQOfficialAdapter::mixedMediaForTest(
        "[img,file=a.jpg]**大吉**", ContentFormat::kMarkdown);
    ASSERT_EQ(md["text"].get<std::string>(), std::string());
    ASSERT_EQ(md["media"][0]["caption"].get<std::string>(), std::string("大吉"));

    const json diceText = QQOfficialAdapter::mixedMediaForTest(
        "Alice 掷出了 D100=42[img,file=data/images/dice/crit.jpg]");
    ASSERT_EQ(diceText["text"].get<std::string>(), std::string());
    ASSERT_EQ(diceText["media"][0]["caption"].get<std::string>(), std::string("Alice 掷出了 D100=42"));

    const json customReply = QQOfficialAdapter::mixedMediaForTest(
        "欢迎[img,file=data/images/welcome.png]新人入群");
    ASSERT_EQ(customReply["text"].get<std::string>(), std::string());
    ASSERT_EQ(customReply["media"][0]["caption"].get<std::string>(), std::string("欢迎新人入群"));
}

TEST(QQOfficialAdapter, PrefersMixedImageTextOverRichCardAndSplit) {
    const json mixedDice = QQOfficialAdapter::sendPlanForTest(
        "{pc} 掷骰：[img,file=a.jpg]D100=8", ContentFormat::kPlainText, true);
    ASSERT_FALSE(mixedDice["rich"].get<bool>());
    ASSERT_EQ(mixedDice["text"].get<std::string>(), std::string());
    ASSERT_EQ(mixedDice["media"][0]["caption"].get<std::string>(), std::string("{pc} 掷骰：D100=8"));

    const json richOnly = QQOfficialAdapter::sendPlanForTest(
        "Alice 掷骰：D100=8", ContentFormat::kPlainText, true);
    ASSERT_TRUE(richOnly["rich"].get<bool>());
    ASSERT_EQ(richOnly["text"].get<std::string>(), std::string("Alice 掷骰：D100=8"));
    ASSERT_TRUE(richOnly["media"].empty());

    const json reply = QQOfficialAdapter::sendPlanForTest(
        "签到成功[img,file=ok.jpg]明天再来");
    ASSERT_FALSE(reply["rich"].get<bool>());
    ASSERT_EQ(reply["text"].get<std::string>(), std::string());
    ASSERT_EQ(reply["media"][0]["caption"].get<std::string>(), std::string("签到成功明天再来"));
}

TEST(QQOfficialAdapter, MixedMarkdownPutsCaptionAboveNativeImage) {
    const auto body = QQOfficialAdapter::mixedMarkdownBodyForTest("大吉", "qqbot-media://image/v1/token");
    ASSERT_EQ(body, std::string("大吉\n\n![image](qqbot-media://image/v1/token)"));
    const auto empty = QQOfficialAdapter::mixedMarkdownBodyForTest("", "qqbot-media://image/v1/token");
    ASSERT_EQ(empty, std::string("![image](qqbot-media://image/v1/token)"));
    const auto escaped = QQOfficialAdapter::mixedMarkdownBodyForTest("*凶*", "https://example.test/a.png");
    ASSERT_TRUE(escaped.find("![image](https://example.test/a.png)") != std::string::npos);
    ASSERT_TRUE(escaped.find("*凶*") == std::string::npos);
}

TEST(QQOfficialAdapter, MediaMessageContentUsesCaptionOrInvisiblePlaceholder) {
    ASSERT_EQ(QQOfficialAdapter::mediaMessageContentForTest("大吉"), std::string("大吉"));
    ASSERT_EQ(QQOfficialAdapter::mediaMessageContentForTest(""),
              QQOfficialAdapter::mediaPlaceholderForTest());
    ASSERT_EQ(QQOfficialAdapter::mixedMediaContentForTest("大吉"), std::string("大吉"));
    ASSERT_EQ(QQOfficialAdapter::mixedMediaContentForTest(""),
              QQOfficialAdapter::mediaPlaceholderForTest());
    ASSERT_EQ(QQOfficialAdapter::mixedMediaContentForTest("大吉", "HP 10/10"),
              std::string("HP 10/10\n大吉"));
    ASSERT_TRUE(QQOfficialAdapter::mixesImageCaptionForTest(1));
    ASSERT_FALSE(QQOfficialAdapter::mixesImageCaptionForTest(4));
}

TEST(QQOfficialAdapter, MediaPlaceholderIsNotVisibleZero) {
    const auto placeholder = QQOfficialAdapter::mediaPlaceholderForTest();
    ASSERT_FALSE(placeholder.empty());
    ASSERT_TRUE(placeholder != std::string("0"));
    ASSERT_TRUE(placeholder != std::string(" "));
}

TEST(QQOfficialAdapter, MissingDeckImageIsNotTreatedAsUploadableLocalFile) {
    std::string path;
    ASSERT_EQ(QQOfficialAdapter::localFileKindForTest("data/images/TAROT/missing.jpg", path), 2);
    ASSERT_EQ(QQOfficialAdapter::localFileKindForTest("base64://AAAA", path), 2);
    ASSERT_EQ(QQOfficialAdapter::localFileKindForTest("https://example.test/a.png", path), 0);
}

TEST(QQOfficialAdapter, CataloguedDeckImageResolvesToReadableFile) {
    namespace fs = std::filesystem;
    const auto folder = fs::temp_directory_path() / ("dice-next-qq-img-"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    auto previous = dice::image_resources::current();
    auto service = std::make_shared<dice::image_resources::Service>(folder / "data");
    dice::image_resources::setDefault(service);
    const std::string jpeg = std::string("\xff\xd8\xff\xe0", 4) + "official-jpeg-body";
    service->upload("TAROT", "a17.jpg", jpeg);
    std::string path;
    ASSERT_EQ(QQOfficialAdapter::localFileKindForTest("data/images/TAROT/a17.jpg", path), 1);
    ASSERT_TRUE(fs::is_regular_file(dice::image_resources::fromUtf8(path)));
    dice::image_resources::setDefault(std::move(previous));
    std::error_code ec;
    fs::remove_all(folder, ec);
}

TEST(QQOfficialAdapter, MixedSendDoesNotCrashWhenMediaTotalIsString) {
    namespace fs = std::filesystem;
    const auto folder = fs::temp_directory_path() / ("dice-next-qq-mix-"
        + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    auto previous = dice::image_resources::current();
    auto service = std::make_shared<dice::image_resources::Service>(folder / "data");
    dice::image_resources::setDefault(service);
    const std::string jpeg = std::string("\xff\xd8\xff\xe0", 4) + "mix-jpeg-body";
    service->upload("deck", "b1.jpg", jpeg);
    auto adapter = std::make_shared<QQOfficialAdapter>("mix-total");
    adapter->configure({{"appId", "app"}, {"appSecret", "fixture-only"}});
    adapter->setMediaIndexDirForTest(folder / "media");
    int lists = 0, prepares = 0;
    std::string digest;
    adapter->setApiTransportForTest([&](auto, const std::string& path, const json& body, auto cb) {
        if (path == "/v2/media-images") {
            ++lists;
            cb(QQOfficialAdapter::apiResponseForTest(200, {{"total", "1"}, {"images", json::array()}}));
            return;
        }
        if (path == "/v2/media-images/prepare") {
            ++prepares;
            digest = body["md5"].get<std::string>();
            cb(QQOfficialAdapter::apiResponseForTest(200, {{"upload_id", "upload"},
                {"presigned_url", "https://bucket.cos.ap-guangzhou.myqcloud.com/image?signature=test"}}));
            return;
        }
        if (path == "/v2/media-images/complete") {
            cb(QQOfficialAdapter::apiResponseForTest(200, {{"image_id", "img"},
                {"url", "qqbot-media://image/v1/img"}}));
            return;
        }
        cb(QQOfficialAdapter::apiResponseForTest(200, json::object()));
    });
    adapter->setMaterialTransportForTest([&](const auto&, auto cb) {
        auto response = drogon::HttpResponse::newHttpResponse();
        response->addHeader("ETag", "\"" + digest + "\"");
        cb(drogon::ReqResult::Ok, response);
    });
    Message msg;
    msg.type = MessageType::kGroup;
    msg.targetId = "group";
    msg.content = "凶[img,file=data/images/deck/b1.jpg]";
    adapter->sendMessage(msg);
    ASSERT_EQ(lists, 1);
    ASSERT_EQ(prepares, 1);
    dice::image_resources::setDefault(std::move(previous));
    std::error_code ec;
    fs::remove_all(folder, ec);
}

TEST(QQOfficialAdapter, KeepsOfficialHardSizeLimit) {
    // 官方硬上限 200MB，超过直接报 850031；预检靠这个常量。
    ASSERT_EQ(QQOfficialAdapter::mediaHardLimitForTest(), static_cast<size_t>(200) * 1024 * 1024);
}

namespace {
struct CardModeScope {
    PresentationStyle previous = IAdapter::presentationStyle();
    CardModeScope() { IAdapter::setPresentationStyle(PresentationStyle::kStandard); }
    ~CardModeScope() { IAdapter::setPresentationStyle(previous); }
};
Message statusReply() {
    Message msg;
    msg.platform = "qq_official"; msg.targetId = "canonical-group"; msg.senderId = "canonical-user";
    msg.extra = {{"__identity_native_sender", "real-openid"}};
    auto card = std::make_shared<qq_rich::Card>();
    card->title = "调查员"; card->original = "生命值已修改：7"; card->footer = "已绑卡";
    card->vitals = {{"HP", 7, 14}, {"SAN", 65, 99}};
    card->changes = {{"生命值", 14, 7}};
    card->commands = {{"修改属性", ".st "}, {"查看状态", ".pc status"}};
    msg.qqRichReply = card;
    return msg;
}
}

TEST(QQRichReply, PayloadUsesOptInAndKeepsExactPlainFallback) {
    CardModeScope mode;
    QQOfficialAdapter adapter("test");
    ASSERT_TRUE(adapter.configure({{"appId", "test"}, {"appSecret", "not-a-real-secret"}}));
    auto msg = statusReply();
    auto original = msg.qqRichReply->original;
    auto body = adapter.textPayload(msg, original, ContentFormat::kPlainText);
    ASSERT_FALSE(body.contains("keyboard"));
    ASSERT_TRUE(body["markdown"]["content"].get<std::string>().find("HP") == std::string::npos);
    ASSERT_TRUE(adapter.configure({{"appId", "test"}, {"appSecret", "not-a-real-secret"}, {"qqRichReplies", "math"}, {"qqInteractions", "links"}}));
    body = adapter.textPayload(msg, original, ContentFormat::kPlainText);
    auto text = body["markdown"]["content"].get<std::string>();
    ASSERT_TRUE(text.find("\\rule{50px}") != std::string::npos);
    ASSERT_TRUE(text.find("7/14") != std::string::npos);
    ASSERT_TRUE(text.find("<qqbot-cmd-input") != std::string::npos);
    ASSERT_TRUE(text.find("<qqbot-cmd-enter") == std::string::npos);
    body = adapter.textPayload(msg, original, ContentFormat::kPlainText, 1);
    text = body["markdown"]["content"].get<std::string>();
    ASSERT_TRUE(text.find("\\rule") == std::string::npos);
    ASSERT_TRUE(text.find("qqbot-cmd") == std::string::npos);
    body = adapter.textPayload(msg, original, ContentFormat::kPlainText, 2);
    ASSERT_FALSE(body.contains("markdown"));
    ASSERT_FALSE(body.contains("keyboard"));
    ASSERT_EQ(body["content"].get<std::string>(), original);
    IAdapter::setPresentationStyle(PresentationStyle::kTraditional);
    ASSERT_FALSE(adapter.textPayload(msg, original, ContentFormat::kPlainText).contains("markdown"));
}

TEST(MessageFormat, AdapterProfileOverridesTheGlobalOne) {
    CardModeScope mode;
    QQOfficialAdapter adapter("test");
    ASSERT_TRUE(adapter.effectivePresentationStyle() == PresentationStyle::kStandard);
    adapter.setMessageFormatOverride(IAdapter::parseFormatOverride("traditional"));
    ASSERT_TRUE(adapter.effectivePresentationStyle() == PresentationStyle::kTraditional);
    IAdapter::setPresentationStyle(PresentationStyle::kTraditional);
    adapter.setMessageFormatOverride(IAdapter::parseFormatOverride("visual"));
    ASSERT_TRUE(adapter.effectivePresentationStyle() == PresentationStyle::kVisual);
    adapter.setMessageFormatOverride(IAdapter::parseFormatOverride("inherit"));
    ASSERT_TRUE(adapter.effectivePresentationStyle() == PresentationStyle::kTraditional);
}

TEST(QQRichReply, ConversationPlainModeSuppressesMarkdownCardAndKeyboard) {
    CardModeScope mode;
    QQOfficialAdapter adapter("test");
    ASSERT_TRUE(adapter.configure({{"appId", "test"}, {"appSecret", "not-a-real-secret"},
        {"qqRichReplies", "math"}, {"qqInteractions", "buttons"}}));
    auto msg = statusReply();
    msg.forcePlainText = true;
    auto body = adapter.textPayload(msg, msg.qqRichReply->original, ContentFormat::kPlainText);
    ASSERT_FALSE(body.contains("markdown"));
    ASSERT_FALSE(body.contains("keyboard"));
    ASSERT_EQ(body["content"].get<std::string>(), msg.qqRichReply->original);
    body = adapter.textPayload(msg, "**结果**：`1D1=1`", ContentFormat::kMarkdown);
    ASSERT_EQ(body["content"].get<std::string>(), "结果：1D1=1");
    msg.forcePlainText = false;
    adapter.plainTextResolver = [](const Message&) { return true; };
    ASSERT_FALSE(adapter.textPayload(msg, "text", ContentFormat::kPlainText).contains("markdown"));
    msg.textPreferenceCaptured = true; // In-flight reply retains the mode captured at receipt.
    ASSERT_TRUE(adapter.textPayload(msg, "text", ContentFormat::kPlainText).contains("markdown"));
    IAdapter::setPresentationStyle(PresentationStyle::kTraditional);
    ASSERT_FALSE(adapter.textPayload(msg, "text", ContentFormat::kPlainText).contains("markdown"));
}

TEST(QQRichReply, DirectSendsResolveStoredDestinationWithoutCrossingAccountsOrPrivateChats) {
    CardModeScope mode;
    struct TempDir {
        std::filesystem::path path = std::filesystem::temp_directory_path() /
            ("dice-text-destination-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        TempDir() { std::filesystem::create_directory(path); }
        ~TempDir() { std::error_code ec; std::filesystem::remove_all(path, ec); }
    } dir;
    Database db;
    ASSERT_TRUE(db.open((dir.path / "test.db").string()));
    AdapterManager manager(db);
    auto adapter = std::make_shared<QQOfficialAdapter>("one");
    ASSERT_TRUE(adapter->configure({{"appId", "test"}, {"appSecret", "not-a-real-secret"}}));
    manager.registerAdapter(adapter);
    setAccountGroupSetting(*db.getStorage(), "one", "qq_official", "public-group", "native-group",
        "replyTextGroup", "1");
    Message msg; msg.targetId = "public-group";
    ASSERT_FALSE(adapter->textPayload(msg, "**text**", ContentFormat::kMarkdown).contains("markdown"));
    msg.targetId = "native-group";
    ASSERT_FALSE(adapter->textPayload(msg, "**text**", ContentFormat::kMarkdown).contains("markdown"));
    msg.type = MessageType::kPrivate;
    ASSERT_TRUE(adapter->textPayload(msg, "**text**", ContentFormat::kMarkdown).contains("markdown"));
    msg.type = MessageType::kGroup; msg.targetId = "different-group";
    ASSERT_TRUE(adapter->textPayload(msg, "**text**", ContentFormat::kMarkdown).contains("markdown"));
    auto second = std::make_shared<QQOfficialAdapter>("two");
    ASSERT_TRUE(second->configure({{"appId", "test2"}, {"appSecret", "not-a-real-secret"}}));
    manager.registerAdapter(second);
    msg.targetId = "public-group";
    ASSERT_TRUE(second->textPayload(msg, "**text**", ContentFormat::kMarkdown).contains("markdown"));
}

TEST(QQRichReply, ButtonsAreConfirmableAndRestrictedToTransportSender) {
    CardModeScope mode;
    QQOfficialAdapter adapter("test");
    ASSERT_TRUE(adapter.configure({{"appId", "test"}, {"appSecret", "not-a-real-secret"}, {"qqRichReplies", "markdown"}, {"qqInteractions", "buttons"}}));
    auto msg = statusReply();
    auto body = adapter.textPayload(msg, msg.qqRichReply->original, ContentFormat::kPlainText);
    auto action = body["keyboard"]["content"]["rows"][0]["buttons"][0]["action"];
    ASSERT_EQ(action["type"].get<int>(), 2);
    ASSERT_FALSE(action["enter"].get<bool>());
    ASSERT_EQ(action["permission"]["type"].get<int>(), 0);
    ASSERT_EQ(action["permission"]["specify_user_ids"][0].get<std::string>(), "real-openid");
    ASSERT_EQ(action["data"].get<std::string>(), ".st ");
    msg.extra = json::object();
    ASSERT_FALSE(adapter.textPayload(msg, msg.qqRichReply->original, ContentFormat::kPlainText).contains("keyboard"));
    ASSERT_FALSE(adapter.textPayload(msg, "plugin replacement", ContentFormat::kPlainText).contains("keyboard"));
    msg.type = MessageType::kChannel;
    ASSERT_FALSE(adapter.textPayload(msg, msg.qqRichReply->original, ContentFormat::kPlainText).contains("markdown"));
}

TEST(QQRichReply, GenericUsageActionsBecomePrefillControlsOnlyOnOfficialRichOutput) {
    CardModeScope mode;
    QQOfficialAdapter adapter("test");
    ASSERT_TRUE(adapter.configure({{"appId", "test"}, {"appSecret", "not-a-real-secret"},
        {"qqRichReplies", "markdown"}, {"qqInteractions", "buttons"}}));
    Message msg;
    msg.platform = "qq_official";
    msg.type = MessageType::kGroup;
    msg.extra = {{"__identity_native_sender", "real-openid"}};
    msg.presentationActions = {{"新建人物卡", ".pc new "}, {"查看人物卡", ".pc show"}};
    const std::string usage = ".pc new <名字> // 新建人物卡";
    auto body = adapter.textPayload(msg, usage, ContentFormat::kMarkdown);
    ASSERT_TRUE(body.contains("keyboard"));
    ASSERT_EQ(body["keyboard"]["content"]["rows"][0]["buttons"][0]["action"]["data"].get<std::string>(),
              std::string(".pc new "));
    ASSERT_FALSE(body["keyboard"]["content"]["rows"][0]["buttons"][0]["action"]["enter"].get<bool>());

    ASSERT_TRUE(adapter.configure({{"appId", "test"}, {"appSecret", "not-a-real-secret"},
        {"qqRichReplies", "markdown"}, {"qqInteractions", "links"}}));
    body = adapter.textPayload(msg, usage, ContentFormat::kMarkdown);
    ASSERT_TRUE(body["markdown"]["content"].get<std::string>().find(
        "<qqbot-cmd-input text=\".pc%20new%20\"") != std::string::npos);

    msg.forcePlainText = true;
    ASSERT_FALSE(adapter.textPayload(msg, usage, ContentFormat::kMarkdown).contains("keyboard"));
    ASSERT_FALSE(adapter.textPayload(msg, usage, ContentFormat::kMarkdown).contains("markdown"));
    msg.forcePlainText = false;
    msg.platform = "onebot_v11";
    body = adapter.textPayload(msg, usage, ContentFormat::kMarkdown);
    ASSERT_FALSE(body.contains("keyboard"));
    ASSERT_TRUE(body["markdown"]["content"].get<std::string>().find("qqbot-cmd-input") == std::string::npos);
}

TEST(QQRichReply, UsageKeyboardFitsTenSafeShortLabels) {
    std::vector<qq_rich::Command> commands;
    for (int i = 0; i < 12; ++i)
        commands.push_back({"这是一个很长的操作按钮" + std::to_string(i), ".pc action " + std::to_string(i)});
    const auto keys = qq_rich::keyboard(commands, "real-openid");
    ASSERT_EQ(keys["content"]["rows"].size(), static_cast<size_t>(5));
    ASSERT_EQ(keys["content"]["rows"][4]["buttons"].size(), static_cast<size_t>(2));
    ASSERT_EQ(keys["content"]["rows"][0]["buttons"][0]["render_data"]["label"].get<std::string>(),
              std::string("这是一个很长的操作…"));
}

TEST(QQRichReply, ButtonCaptionsOmitExamplesWithoutTruncatingCommands) {
    const std::vector<qq_rich::Command> commands = {
        {"设置默认骰，如 .set 20", ".set "},
        {"恢复默认骰（100 面）", ".set"},
        {"Check again, e.g. .rc STR-20", ".rc STR-20"}
    };
    const auto keys = qq_rich::keyboard(commands, "real-openid");
    const auto& button = keys["content"]["rows"][0]["buttons"][0];
    ASSERT_EQ(button["render_data"]["label"].get<std::string>(), "设置默认骰");
    ASSERT_EQ(button["render_data"]["visited_label"].get<std::string>(), "设置默认骰");
    ASSERT_EQ(button["action"]["data"].get<std::string>(), ".set ");
    ASSERT_EQ(qq_rich::shortLabel(commands[1].label), "恢复默认骰");
    ASSERT_EQ(qq_rich::shortLabel(commands[2].label), "Check…");
    ASSERT_EQ(qq_rich::shortLabel("1234567890"), "1234567890");
    ASSERT_EQ(qq_rich::shortLabel("12345678901"), "123456789…");
    ASSERT_TRUE(qq_rich::commandLinks(commands).find("show=\"" + qq_rich::urlEncode("设置默认骰") + "\"") != std::string::npos);
}

TEST(QQRichReply, DynamicTextCannotInjectActionsImagesOrMath) {
    qq_rich::Card card;
    card.title = "<qqbot-cmd-enter text=\"attack\" /> $\\color{red}$ [CQ:image,file=https://example.test/a]";
    card.original = card.title;
    card.vitals = {{"HP", -2, 14}, {"SAN", 120, 99}, {"MP", 1, 0}};
    card.commands = {{"bad\" label", ".st \"quoted\" &value"}};
    const auto text = qq_rich::render(card, true, true);
    ASSERT_TRUE(text.find("<qqbot-cmd-enter") == std::string::npos);
    ASSERT_TRUE(text.find("[CQ:image") == std::string::npos);
    ASSERT_TRUE(text.find("$\\color{red}$") == std::string::npos);
    ASSERT_TRUE(text.find("%22quoted%22%20%26value") != std::string::npos);
    ASSERT_EQ(qq_rich::filledCells(card.vitals[0]), 0);
    ASSERT_EQ(qq_rich::filledCells(card.vitals[1]), 10);
    ASSERT_EQ(qq_rich::bar(card.vitals[2], true), std::string());
    ASSERT_TRUE(text.find("120/99") != std::string::npos);
    ASSERT_EQ(qq_rich::signedDelta({"x", (std::numeric_limits<int>::min)(), (std::numeric_limits<int>::max)()}), "+4294967295");
}

TEST(QQRichReply, OversizePresentationFallsBackWithoutTruncation) {
    CardModeScope mode;
    QQOfficialAdapter adapter("test");
    ASSERT_TRUE(adapter.configure({{"appId", "test"}, {"appSecret", "not-a-real-secret"}, {"qqRichReplies", "math"}}));
    auto msg = statusReply();
    auto card = std::make_shared<qq_rich::Card>(*msg.qqRichReply);
    card->title = std::string(4000, 'x');
    msg.qqRichReply = card;
    auto body = adapter.textPayload(msg, card->original, ContentFormat::kPlainText);
    ASSERT_FALSE(body.contains("markdown"));
    ASSERT_EQ(body["content"].get<std::string>(), card->original);
}

TEST(QQRichReply, SnBannerWorksWithoutRichCardsAndDowngradesWithoutFormulaLeakage) {
    CardModeScope mode;
    QQOfficialAdapter adapter("test");
    ASSERT_TRUE(adapter.configure({{"appId", "test"}, {"appSecret", "test"}, {"qqRichReplies", "off"}}));
    Message msg;
    msg.platform = "qq_official";
    msg.snBanner = "希亚 SAN50 HP0/0 DEX0";
    auto body = adapter.textPayload(msg, "D100=50", ContentFormat::kPlainText);
    ASSERT_EQ(body["markdown"]["content"].get<std::string>(),
        "$\\scriptsize\\textcolor{#E5484D}{\\text{希亚 SAN50 HP0/0 DEX0}}$\n\nD100=50");
    for (const auto* style : {"small_red", "quote", "plain", "custom"}) {
        msg.snBannerStyle = style;
        msg.snBannerTemplate = "**{sn}**";
        body = adapter.textPayload(msg, "D100=50", ContentFormat::kPlainText, 1);
        ASSERT_EQ(body["markdown"]["content"].get<std::string>(), msg.snBanner + "\n\nD100=50");
        body = adapter.textPayload(msg, "**D100=50**", ContentFormat::kMarkdown, 2);
        ASSERT_EQ(body["content"].get<std::string>(), msg.snBanner + "\nD100=50");
    }
    msg.forcePlainText = true;
    msg.textPreferenceCaptured = true;
    body = adapter.textPayload(msg, "D100=50", ContentFormat::kPlainText);
    ASSERT_FALSE(body.contains("markdown"));
    ASSERT_EQ(body["content"].get<std::string>(), msg.snBanner + "\nD100=50");
    msg.snBannerStyle = "off";
    ASSERT_EQ(adapter.textPayload(msg, "x", ContentFormat::kPlainText)["content"].get<std::string>(), "x");
}

TEST(QQRichReply, CompactCardKeepsTrueValuesAndBoundedNumericMath) {
    auto card = *statusReply().qqRichReply;
    card.body = "";
    card.changes = {{"生命值", 14, 12}, {"危险$\\href{url}{x}", 12, 14}};
    card.vitals = {{"HP", 12, 14}, {"SAN", 65, 99}};
    auto text = qq_rich::render(card, true, true);
    ASSERT_TRUE(text.find("\\rule{86px}") != std::string::npos);
    ASSERT_TRUE(text.find("\\rule{66px}") != std::string::npos);
    ASSERT_TRUE(text.find("14\\xrightarrow{-2}\\textcolor{#EF4444}{12}") != std::string::npos);
    ASSERT_TRUE(text.find("12\\xrightarrow{+2}\\textcolor{#10B981}{14}") != std::string::npos);
    ASSERT_TRUE(text.find("\\href") == std::string::npos);
    ASSERT_TRUE(text.find(card.original) == std::string::npos);
    ASSERT_TRUE(text.find(" /> · <qqbot-cmd-input") != std::string::npos);
    text = qq_rich::render(card, false, false);
    ASSERT_TRUE(text.find("14 → **12** (-2)") != std::string::npos);
    ASSERT_TRUE(text.find("\\xrightarrow") == std::string::npos);
}

TEST(QQRichReply, ForeignPlatformAndExplicitMarkdownCannotConsumeStructuredCard) {
    CardModeScope mode;
    QQOfficialAdapter adapter("test");
    ASSERT_TRUE(adapter.configure({{"appId", "test"}, {"appSecret", "test"}, {"qqRichReplies", "math"}, {"qqInteractions", "buttons"}}));
    auto msg = statusReply();
    const auto original = msg.qqRichReply->original;
    for (const auto* platform : {"onebot_v11", "milky", "discord", "kook"}) {
        msg.platform = platform;
        auto body = adapter.textPayload(msg, original, ContentFormat::kPlainText);
        ASSERT_FALSE(body.contains("keyboard"));
        ASSERT_EQ(body["markdown"]["content"].get<std::string>(), original);
    }
    msg.platform = "qq_official";
    auto body = adapter.textPayload(msg, original, ContentFormat::kMarkdown);
    ASSERT_FALSE(body.contains("keyboard"));
    ASSERT_EQ(body["markdown"]["content"].get<std::string>(), original);
}
