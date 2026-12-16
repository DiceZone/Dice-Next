#include "test_framework.h"
#include "../src/service/storage_service.h"
#include <chrono>
#include <fstream>
#include <nlohmann/json.hpp>

namespace {
namespace fs = std::filesystem;
using namespace std::chrono_literals;
using namespace dice::storage_usage;
using J = nlohmann::json;
struct StorageFixture {
    fs::path base = fs::temp_directory_path() /
        ("dice-storage-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    Locations paths{base / "core", "data/dice.db", base / "binary"};
    StorageFixture() {
        fs::create_directories(paths.root);
        std::ofstream(paths.binary) << "core";
    }
    ~StorageFixture() { std::error_code ec; fs::remove_all(base, ec); }
    fs::path add(const fs::path& name, std::chrono::hours age = 240h) {
        const auto file = paths.root / name;
        fs::create_directories(file.parent_path());
        std::ofstream(file) << "abc";
        fs::last_write_time(file, fs::file_time_type::clock::now() - age);
        return file;
    }
};
}

TEST(Storage, OnlySelectedExpiredArtifactsAreDeleted) {
    StorageFixture f;
    auto old = f.add("data/logs/app/dice-20260101-182233-1_2026-01-02.log");
    auto recent = f.add("data/logs/app/dice-20260101-182233-1_2026-01-03.jsonl", 36h);
    auto part = f.add("updates/downloads/DiceNext-3.1.1-arm64.apk.part-234-abdc-0");
    auto transfer = f.add("data/tmp/gf_123_1.bin", 2h);
    auto fresh = f.add("data/tmp/gf_123_2.bin", 0h);
    auto image = f.add("data/image-tmp/abcde01234567890abcde01234567890/images.zip");
    auto keep = f.add("data/image-tmp/abcde01234567890abcde01234567890/backup/a.png");
    auto complete = f.add("updates/downloads/DiceNext-3.1.1-arm64.apk");
    auto backup = f.add("data/backups/dicenext_bak_a.zip");
    auto cache = f.add("data/images/cache/log/example.png");
    auto db = f.add("data/dice.db");
    auto config = f.add("config/dice.json");
    auto log = f.add("data/logs/my-session.txt");
    auto unknown = f.add("data/tmp/unknown.bin");
    auto snapshot = scan(f.paths, nullptr);
    ASSERT_EQ(snapshot.at("core_bytes").get<int>(), 4);
    ASSERT_EQ(snapshot.at("data_bytes").get<int>(), 42);
    ASSERT_FALSE(snapshot.at("incomplete").get<bool>());
    const auto result = scan(f.paths, {{"scan_id",snapshot.at("scan_id")},{"categories",{"logs","exports","updates"}}});
    ASSERT_EQ(result.at("removed").get<int>(), 3);
    ASSERT_EQ(result.at("released_bytes").get<int>(), 9);
    ASSERT_EQ(result.at("data_bytes").get<int>(), 33);
    for (auto& file : {old, part, image}) ASSERT_FALSE(fs::exists(file));
    for (auto& file : {recent, transfer, fresh, keep, complete, backup, cache, db, config, log, unknown})
        ASSERT_TRUE(fs::exists(file));
}

TEST(Storage, NoUnapprovedFilesOrLinks) {
    StorageFixture f;
    const auto outside = f.add("../outside/gf_111_1.bin");
    std::error_code ec;
    fs::create_directory_symlink(outside.parent_path(), f.paths.root / "data", ec);
    if (!ec) {
        auto report = scan(f.paths, nullptr);
        ASSERT_EQ(report.at("data_bytes").get<int>(), 0);
        fs::remove(f.paths.root / "data");
    }
    auto old = f.add("data/tmp/gf_111_2.bin");
    fs::create_symlink(outside, old.parent_path() / "gf_111_3.bin", ec);
    auto snapshot = scan(f.paths, nullptr);
    ASSERT_EQ(snapshot.at("data_bytes").get<int>(), 3);
    auto newer = f.add("data/tmp/gf_111_4.bin");
    J request{{"scan_id", snapshot.at("scan_id")}, {"categories", {"transfers"}}};
    auto stale = scan(f.paths, request);
    ASSERT_TRUE(stale.at("stale").get<bool>());
    ASSERT_TRUE(fs::exists(old) && fs::exists(newer));
    request["scan_id"] = stale.at("scan_id");
    for (auto key : {"../outside", "other", "databases", "backups", "images", "transfers"}) {
        request["categories"] = {"transfers", key};
        bool rejected = false;
        try { scan(f.paths, request); } catch (const std::invalid_argument&) { rejected = true; }
        ASSERT_TRUE(rejected);
        ASSERT_TRUE(fs::exists(old) && fs::exists(newer));
    }
    request["categories"] = {"transfers"};
    ASSERT_EQ(scan(f.paths, request).at("removed").get<int>(), 2);
    ASSERT_TRUE(fs::exists(outside));
}

TEST(Storage, CustomDatabaseDoesNotScanUnrelatedFiles) {
    StorageFixture f;
    f.paths.database = f.add("../custom/primary.db");
    f.add("../custom/cards.db-wal");
    f.add("../custom/unrelated.txt");
    const auto result = scan(f.paths, nullptr);
    ASSERT_EQ(result.at("data_bytes").get<int>(), 6);
    ASSERT_FALSE(result.at("incomplete").get<bool>());
    ASSERT_TRUE(fs::file_size(coreBinary()) > 0);
}

TEST(Storage, ProtectConfiguredDatabaseEvenWithTemporaryName) {
    StorageFixture f;
    f.paths.database = f.add("data/tmp/gf_100_1.bin");
    const auto old = f.add("data/tmp/gf_101_1.bin");
    const auto report = scan(f.paths, nullptr);
    const auto result = scan(f.paths, {{"scan_id", report.at("scan_id")}, {"categories", {"transfers"}}});
    ASSERT_TRUE(fs::exists(f.paths.database));
    ASSERT_FALSE(fs::exists(old));
    ASSERT_EQ(result.at("removed").get<int>(), 1);
}
