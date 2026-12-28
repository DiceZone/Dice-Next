#include "test_framework.h"
#include "test_watchdog.h"
#include "../src/core/deck/card_deck.h"
#include "../src/core/deck/deck_file_utils.h"

#include <filesystem>
#include <fstream>
#include <chrono>
#include <nlohmann/json.hpp>
#include <set>
#include <string>
#include <vector>
#include <algorithm>
#include <atomic>
#include <thread>

namespace {

namespace fs = std::filesystem;
using json = nlohmann::json;

fs::path bundledDeckDir() {
    return fs::path(__FILE__).parent_path().parent_path() /
           "resources" / "default-data" / "decks";
}

}  // namespace

TEST(BundledDecks, LegacyCollectionIsCompleteAndLoadable) {
    const fs::path deckDir = bundledDeckDir();
    const fs::path collection = deckDir / "legacy-builtins.json";
    ASSERT_TRUE(fs::is_regular_file(collection));

    std::ifstream input(collection, std::ios::binary);
    ASSERT_TRUE(input.good());
    json document;
    input >> document;
    ASSERT_TRUE(document.is_object());
    ASSERT_EQ(document.size(), static_cast<size_t>(69));

    const std::vector<std::string> required{
        "数字", "大写字母", "小写字母", "大写英文", "小写英文",
        "天干", "地支", "硬币", "扑克牌", "麻将牌", "性别",
        "塔罗牌", "塔罗牌占卜", "调查员信息"
    };
    for (const auto& name : required) {
        ASSERT_TRUE(document.contains(name));
        ASSERT_TRUE(document.at(name).is_array());
        ASSERT_FALSE(document.at(name).empty());
        for (const auto& card : document.at(name)) ASSERT_TRUE(card.is_string());
    }

    dice::CardDeck decks;
    ASSERT_TRUE(decks.loadDir(deckDir.string()) >= 69);
    for (const auto& name : required) ASSERT_TRUE(decks.has(name));
    ASSERT_EQ(decks.getSourceFile("硬币"), std::string("legacy-builtins.json"));
    auto source = decks.getSourceInfo("硬币");
    ASSERT_TRUE(source.has_value());
    ASSERT_TRUE(source->bundled);

    const std::set<std::string> coinFaces{"正", "反"};
    for (int attempt = 0; attempt < 16; ++attempt) {
        auto result = decks.drawFromDeck("硬币");
        ASSERT_TRUE(result.has_value());
        ASSERT_TRUE(coinFaces.contains(*result));
    }

    auto investigator = decks.drawFromDeck("调查员信息");
    ASSERT_TRUE(investigator.has_value());
    ASSERT_FALSE(investigator->empty());
    ASSERT_EQ(investigator->find('{'), std::string::npos);
}

TEST(BundledDecks, DeckFilenamesStayInsideFlatJsonDirectory) {
    using dice::deck_files::isSafeJsonFilename;
    ASSERT_TRUE(isSafeJsonFilename("my-deck.json"));
    ASSERT_TRUE(isSafeJsonFilename("中文牌堆.json"));
    ASSERT_FALSE(isSafeJsonFilename("../config/server.json"));
    ASSERT_FALSE(isSafeJsonFilename("..\\config\\server.json"));
    ASSERT_FALSE(isSafeJsonFilename("folder/deck.json"));
    ASSERT_FALSE(isSafeJsonFilename("deck.JSON"));
    ASSERT_FALSE(isSafeJsonFilename("deck.json.bak"));
    ASSERT_FALSE(isSafeJsonFilename("CON.json"));
    ASSERT_FALSE(isSafeJsonFilename(".json"));
    ASSERT_FALSE(isSafeJsonFilename("bad:name.json"));
}

TEST(BundledDecks, SafeTemplatesShareFunctionsAndNeverEvaluateInsertedData) {
    dice::CardDeck decks;
    int rolls = 0;
    decks.setDiceEval([&](const std::string& expression) {
        ++rolls;
        if (expression == "1d6") return 6LL;
        return 1LL;
    });
    const std::string nickname = "[1d100]{sample:INJECTED}{数字}";
    dice::safe_template::ContextScope context([&](const std::string& key) -> std::optional<std::string> {
        if (key == "nick") return nickname;
        if (key == "print.uid=123") return "Alice(123)";
        if (key == "uid") return "123";
        if (key == "list_all_deck") {
            // This intentionally re-enters the deck catalogue: rendering may
            // never keep its mutex locked across host callbacks.
            return std::to_string(decks.deckNames().size());
        }
        return std::nullopt;
    }, [](const std::string& key) -> std::optional<size_t> {
        return key == "game.pls" ? std::optional<size_t>(3) : std::nullopt;
    });
    TestWatchdog watchdog(std::chrono::seconds(20));
    ASSERT_EQ(decks.expandText("{var:n={ran:7~7}}{n}/{case:n?7=OK&else=NO}/{grade:n?1=LOW&7=HIGH}"), "7/OK/HIGH");
    ASSERT_EQ(decks.expandText("{len:game.pls}/{print:uid=123}/{at:}"), "3/Alice(123)/[CQ:at,qq=123]");
    ASSERT_EQ(decks.expandText("{var:x?{nick}}/{x}"), nickname + "/" + nickname);
    ASSERT_EQ(rolls, 0);
    ASSERT_EQ(decks.expandText("[1d{ran:6~6}] [CQ:image,file=https://example.test/a.png]"), "6 [CQ:image,file=https://example.test/a.png]");
    ASSERT_EQ(rolls, 1);
    ASSERT_EQ(decks.expandText("[img,file=data/images/TAROT/a17.jpg]大吉"),
              "[img,file=data/images/TAROT/a17.jpg]大吉");
    ASSERT_EQ(decks.expandText("中吉[img,file=data/images/TAROT/a17.jpg]"),
              "中吉[img,file=data/images/TAROT/a17.jpg]");
    ASSERT_EQ(rolls, 1);
    ASSERT_EQ(decks.expandText("{case:uid?123=chosen&else=[1d1]}"), "chosen");
    ASSERT_EQ(rolls, 1);
    ASSERT_EQ(decks.expandText(R"(\[1d1] \{ran:1~1} {wait:1}{js:1}{py:1})"), "[1d1] {ran:1~1} {js:1}{py:1}");
    ASSERT_EQ(decks.expandText("{list_all_deck}"), std::to_string(decks.deckNames().size()));
}

TEST(BundledDecks, OneRenderKeepsSnapshotAndDepletionAcrossReferences) {
    const auto root = fs::temp_directory_path() /
        ("dicenext-deck-template-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code ec; fs::remove_all(path,ec); } } cleanup{root};
    fs::create_directories(root);
    { std::ofstream out(root / "test.json"); out << R"({"X":["A","B"],"recursive":["{recursive}{recursive}"],"FormFeed":["deck wins"]})"; }
    dice::CardDeck decks; decks.loadDir(root.string());
    const auto draws = decks.expandText("{X}/{X}");
    ASSERT_TRUE(draws == "A/B" || draws == "B/A");
    ASSERT_EQ(decks.expandText("{FormFeed}"), "deck wins");
    dice::safe_template::ContextScope context([&](const std::string& key) -> std::optional<std::string> {
        if (key != "nick") return std::nullopt;
        decks.reload({}); return "reloaded";
    });
    TestWatchdog watchdog(std::chrono::seconds(20));
    const auto snapshot = decks.expandText("{nick}/{X}");
    ASSERT_TRUE(snapshot == "reloaded/A" || snapshot == "reloaded/B");
    ASSERT_EQ(decks.expandText("{X}"), "{X}");
    decks.loadDir(root.string());
    ASSERT_TRUE(decks.expandText("{recursive}").size() < 131072);
}

TEST(BundledDecks, TextExpansionAndSourceReloadCanRunConcurrently) {
    TestWatchdog watchdog(std::chrono::seconds(20));
    dice::CardDeck decks;
    decks.setDiceEval([](const auto&) { return 1LL; });
    decks.setHelpLookup([](const std::string& name) -> std::optional<std::string> {
        return name=="topic" ? std::optional<std::string>("help") : std::nullopt;
    });
    std::atomic<int> invalid{0}; std::vector<std::thread> workers;
    workers.emplace_back([&] { for (int i=0;i<100;++i) decks.reload({}); });
    for (int worker=0;worker<4;++worker) workers.emplace_back([&] {
        for (int i=0;i<100;++i) {
            const auto text=decks.expandText("{数字} [1d1] {topic}");
            if (text.size()!=8 || text[0]<'0' || text[0]>'9' || text.substr(1)!=" 1 help") ++invalid;
        }
    });
    for (auto& worker:workers) worker.join();
    ASSERT_EQ(invalid.load(),0);
}

TEST(BundledDecks, ReloadAppliesUserOverridesAndDropsRemovedEntries) {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() /
                          ("dicenext-deck-reload-" + std::to_string(nonce));
    const fs::path bundled = root / "release" / "decks";
    const fs::path users = root / "data" / "decks";
    fs::create_directories(bundled);
    fs::create_directories(users);

    {
        std::ofstream out(bundled / "base.json", std::ios::binary);
        out << R"({"共享":["内置"],"仅内置":["保留"]})";
    }
    {
        std::ofstream out(users / "override.json", std::ios::binary);
        out << R"({"共享":["用户"],"仅用户":["临时"]})";
    }

    dice::CardDeck decks;
    decks.reload({bundled.string(), users.string()});
    auto sharedSource = decks.getSourceInfo("共享");
    ASSERT_TRUE(sharedSource.has_value());
    ASSERT_FALSE(sharedSource->bundled);
    ASSERT_EQ(decks.drawFromDeck("共享").value_or(""), std::string("用户"));
    ASSERT_TRUE(decks.has("仅用户"));

    ASSERT_TRUE(fs::remove(users / "override.json"));
    decks.reload({bundled.string(), users.string()});
    sharedSource = decks.getSourceInfo("共享");
    ASSERT_TRUE(sharedSource.has_value());
    ASSERT_TRUE(sharedSource->bundled);
    ASSERT_EQ(decks.drawFromDeck("共享").value_or(""), std::string("内置"));
    ASSERT_FALSE(decks.has("仅用户"));

    std::error_code cleanupError;
    fs::remove_all(root, cleanupError);
}

TEST(BundledDecks, NeutralImageCodesAreNotRolledAsFailedDice) {
    const auto root = fs::temp_directory_path() /
        ("dicenext-deck-img-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code ec; fs::remove_all(path,ec); } } cleanup{root};
    fs::create_directories(root);
    {
        std::ofstream out(root / "test.json");
        out << R"({"测试牌堆":["[img,file=data/images/TAROT/a17.jpg]大吉","中吉[img,file=data/images/TAROT/a17.jpg]"]})";
    }
    dice::CardDeck decks;
    int rolls = 0;
    decks.setDiceEval([&](const std::string&) { ++rolls; return 0LL; });
    ASSERT_TRUE(decks.loadDir(root.string()) >= 1);
    for (int i = 0; i < 8; ++i) {
        const auto card = decks.drawFromDeck("测试牌堆").value_or("");
        ASSERT_TRUE(card.find("[img,file=data/images/TAROT/a17.jpg]") != std::string::npos);
        ASSERT_TRUE(card.find('0') == std::string::npos);
        ASSERT_TRUE(card == "[img,file=data/images/TAROT/a17.jpg]大吉"
                 || card == "中吉[img,file=data/images/TAROT/a17.jpg]");
    }
    ASSERT_EQ(rolls, 0);
    ASSERT_EQ(decks.expandText("[1d1]"), "0");
    ASSERT_EQ(rolls, 1);
}

// Reported with a user deck: 「赛赛DIY」 holds the cards and 「赛赛diy」 = {赛赛DIY} is
// its alias. Folding names together made the alias overwrite the deck and refer to
// itself, so both drew an empty card. Names are case-sensitive, as in Dice!.
TEST(BundledDecks, DeckNamesDifferingOnlyInCaseStayDistinct) {
    const auto root = fs::temp_directory_path() /
        ("dicenext-deck-case-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup { fs::path path; ~Cleanup() { std::error_code ec; fs::remove_all(path,ec); } } cleanup{root};
    fs::create_directories(root);
    {
        std::ofstream out(root / "case.json", std::ios::binary);
        out << R"({"赛赛DIY":["面包：{_面包}"],"赛赛diy":["{赛赛DIY}"],"_面包":["白面包"],)"
               R"("随机赛赛":["{赛赛DIY}\n饮料：可乐"],"Alpha":["upper"],"alpha":["lower"]})";
    }
    dice::CardDeck decks;
    ASSERT_EQ(decks.loadDir(root.string()), 6);
    ASSERT_EQ(decks.drawFromDeck("赛赛DIY").value_or(""), std::string("面包：白面包"));
    ASSERT_EQ(decks.drawFromDeck("赛赛diy").value_or(""), std::string("面包：白面包"));
    ASSERT_EQ(decks.drawFromDeck("随机赛赛").value_or(""), std::string("面包：白面包\n饮料：可乐"));
    ASSERT_EQ(decks.drawFromDeck("Alpha").value_or(""), std::string("upper"));
    ASSERT_EQ(decks.drawFromDeck("alpha").value_or(""), std::string("lower"));
    ASSERT_EQ(decks.expandText("{Alpha}/{alpha}"), std::string("upper/lower"));
    // A name matching no deck exactly still finds one written in another case,
    // always the byte-wise smallest variant.
    ASSERT_TRUE(decks.has("ALPHA"));
    ASSERT_EQ(decks.drawFromDeck("ALPHA").value_or(""), std::string("upper"));
    ASSERT_EQ(decks.expandText("{ALPHA}"), std::string("upper"));
    ASSERT_EQ(decks.getSourceFile("ALPHA"), std::string("case.json"));
    const auto names = decks.deckNames();
    ASSERT_TRUE(std::find(names.begin(), names.end(), "赛赛DIY") != names.end());
    ASSERT_TRUE(std::find(names.begin(), names.end(), "赛赛diy") != names.end());
}
