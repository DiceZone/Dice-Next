// ─── Issue #10: Backup sharing-violation regression tests ────────────
// "automatic backup failed: The process cannot access the file because it is
// being used by another process" came from copying live files while another
// process (or a concurrent backup) held them.  The backup staging now skips
// the data/backups store itself, retries transient Windows locks, and
// serializes manual/automatic backup runs.

#include "test_framework.h"
#include "../src/service/backup_service.h"
#include "../src/service/legacy_archive.h"
#include "../src/config/config_manager.h"
#include "../src/storage/legacy_import_resources.h"

#include <miniz/miniz.h>
#include <miniz/miniz_zip.h>

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <chrono>
#ifdef _WIN32
#include <winioctl.h>
#include <cstddef>
#include <cstring>
#endif

using namespace dice;
namespace fs = std::filesystem;

namespace {

fs::path tempRoot(const char* name) {
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    return fs::temp_directory_path() / (std::string("dice_next_") + name + "_" + std::to_string(nonce));
}

void writeFile(const fs::path& p, const std::string& content) {
    fs::create_directories(p.parent_path());
    std::ofstream f(p, std::ios::binary);
    f << content;
}

std::string readFile(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}

struct RestoreWorkspace {
    fs::path previous = fs::current_path();
    fs::path root = tempRoot("restore_path_guard");
    fs::path workspace = root / "workspace";
    RestoreWorkspace() {
        if (!fs::create_directory(root)) throw std::runtime_error("cannot create restore test root");
        fs::create_directory(workspace);
        fs::current_path(workspace);
    }
    ~RestoreWorkspace() {
        std::error_code ec;
        fs::current_path(previous, ec);
        if (migration_resources::safePath(root.parent_path(), root)) fs::remove_all(root, ec);
    }
};

bool createTestDirectoryLink(const fs::path& target, const fs::path& link, std::error_code& ec) {
#ifdef _WIN32
    // Directory junctions exercise reparse-point rejection without requiring
    // the symlink privilege or changing the machine's developer-mode setting.
    const std::wstring print = fs::absolute(target).native();
    const std::wstring substitute = L"\\??\\" + print;
    struct JunctionBuffer {
        DWORD tag;
        WORD dataLength, reserved;
        WORD substituteOffset, substituteLength, printOffset, printLength;
        wchar_t paths[1];
    };
    const size_t headerSize = offsetof(JunctionBuffer, paths);
    std::vector<unsigned char> bytes(headerSize + (substitute.size() + print.size() + 2) * sizeof(wchar_t), 0);
    auto* buffer = reinterpret_cast<JunctionBuffer*>(bytes.data());
    buffer->tag = IO_REPARSE_TAG_MOUNT_POINT;
    buffer->dataLength = static_cast<WORD>(bytes.size() - 8);
    buffer->substituteLength = static_cast<WORD>(substitute.size() * sizeof(wchar_t));
    buffer->printOffset = static_cast<WORD>((substitute.size() + 1) * sizeof(wchar_t));
    buffer->printLength = static_cast<WORD>(print.size() * sizeof(wchar_t));
    std::memcpy(bytes.data() + headerSize, substitute.c_str(), buffer->substituteLength + sizeof(wchar_t));
    std::memcpy(bytes.data() + headerSize + buffer->printOffset, print.c_str(), buffer->printLength + sizeof(wchar_t));
    if (!fs::create_directory(link, ec)) return false;
    const HANDLE handle = CreateFileW(link.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        ec = std::error_code(GetLastError(), std::system_category());
    } else {
        DWORD returned = 0;
        const bool ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, bytes.data(),
            static_cast<DWORD>(bytes.size()), nullptr, 0, &returned, nullptr) != FALSE;
        if (!ok) ec = std::error_code(GetLastError(), std::system_category());
        CloseHandle(handle);
        if (ok) return true;
    }
    std::error_code ignored;
    fs::remove(link, ignored); // Only the newly-created, empty test directory.
    return false;
#else
    fs::create_directory_symlink(target, link, ec);
    return !ec;
#endif
}

}  // namespace

TEST(BackupRestorePaths, OnlyWhitelistedChildrenAreClearedAndActiveLogsSurvive) {
    RestoreWorkspace f;
    writeFile("data/state.txt", "replace");
    writeFile("data/logs/campaign.txt", "replace");
    writeFile("data/logs/app/current.log", "active log");
    writeFile("config/settings.json", "replace");
    writeFile("image/picture.png", "replace");
    std::string error;
    ASSERT_TRUE(backup::clearForFullRestore("data", true, error));
    ASSERT_FALSE(fs::exists("data/state.txt"));
    ASSERT_FALSE(fs::exists("data/logs/campaign.txt"));
    ASSERT_TRUE(fs::is_regular_file("data/logs/app/current.log"));
    ASSERT_TRUE(backup::clearForFullRestore("config", false, error));
    ASSERT_TRUE(backup::clearForFullRestore("image", false, error));
    ASSERT_TRUE(fs::is_empty("config"));
    ASSERT_TRUE(fs::is_empty("image"));
    ASSERT_TRUE(backup::clearForFullRestore("data", true, error));
}
TEST(BackupMcp, RestoredOldKeysStayInvalidUntilExplicitRotationAndEnablement) {
    RestoreWorkspace f;
    ConfigManager config(fs::absolute("config").string()); ASSERT_TRUE(config.load());
    mcp::Queries queries; queries.status = [](const mcp::QueryContext&) { return nlohmann::json{{"status", "running"}}; };
    auto service = std::make_unique<mcp::Service>(config, (f.root / "audit.db").string(), queries);
    service->configure({{"enabled", true}});
    const auto original = service->createGrant({{"name", "restored client"}, {"tools", {"get_status"}}});
    const auto archived = config.getAll();
    service->revokeGrant(original["id"]); service.reset();
    writeFile("restore-pending/manifest.json", nlohmann::json{{"version", 4}, {"selection", backup::Selection::full().toJson()}}.dump());
    for (auto it = archived.begin(); it != archived.end(); ++it)
        writeFile(fs::path("restore-pending/config") / (it.key() + ".json"), it.value().dump());
    std::string notice; ASSERT_TRUE(backup::applyPendingRestore(notice));
    ASSERT_TRUE(mcp::restoreResetPending());
    ASSERT_TRUE(config.load());
    nlohmann::json snapshot;
    ASSERT_TRUE(mcp::resetRestoredAccess(config, [&](const auto& value) { snapshot = value; }));
    ASSERT_FALSE(mcp::restoreResetPending());
    ASSERT_FALSE(config.get<bool>("server/mcp/enabled"));
    ASSERT_FALSE(snapshot["server"]["mcp"]["grants"][0]["enabled"].get<bool>());
    ASSERT_EQ(snapshot["server"]["mcp"]["grants"][0]["token_hash"].get<std::string>(), std::string());
    service = std::make_unique<mcp::Service>(config, (f.root / "audit.db").string(), queries);
    auto settings = service->settings(); ASSERT_TRUE(settings["restored_access_reset"].get<bool>());
    ASSERT_EQ(settings["grants"][0]["name"].get<std::string>(), std::string("restored client"));
    ASSERT_TRUE(settings["grants"][0]["requires_rotation"].get<bool>());
    bool refused = false;
    try { service->updateGrant(original["id"], {{"name", "restored client"}, {"tools", {"get_status"}}, {"enabled", true}}); }
    catch (const std::invalid_argument&) { refused = true; }
    ASSERT_TRUE(refused);
    const auto regenerated = service->rotateGrant(original["id"]);
    ASSERT_FALSE(regenerated["enabled"].get<bool>()); ASSERT_FALSE(regenerated["requires_rotation"].get<bool>());
    service->updateGrant(original["id"], {{"name", "restored client"}, {"tools", {"get_status"}}, {"enabled", true}});
    service->configure({{"enabled", true}});
    auto request = [&](const std::string& token) {
        mcp::Request r; r.headers = {{"host", "127.0.0.1:18088"}, {"authorization", "Bearer " + token}, {"accept", "application/json, text/event-stream"}, {"content-type", "application/json"}, {"mcp-protocol-version", "2025-11-25"}};
        r.body = nlohmann::json{{"jsonrpc", "2.0"}, {"id", 1}, {"method", "tools/call"}, {"params", {{"name", "get_status"}}}}.dump(); return r;
    };
    ASSERT_EQ(service->handle(request(original["token"])).status, 401);
    ASSERT_EQ(service->handle(request(regenerated["token"])).status, 200);
}
TEST(BackupMcp, FailedSnapshotKeepsRestoreBarrierAndSnapshotRecoveryCannotReviveKeys) {
    RestoreWorkspace f;
    ConfigManager config(fs::absolute("config").string()); ASSERT_TRUE(config.load());
    config.set<nlohmann::json>("server/mcp", {{"enabled", true}, {"grants", {{{"id", "old"}, {"name", "old"}, {"enabled", true}, {"token_hash", std::string(64, 'a')}}}}});
    const auto archived = config.getAll(); mcp::markRestoreReset();
    bool failed = false;
    try { mcp::resetRestoredAccess(config, [](const auto&) { throw std::runtime_error("snapshot failed"); }); }
    catch (const std::runtime_error&) { failed = true; }
    ASSERT_TRUE(failed); ASSERT_TRUE(mcp::restoreResetPending()); ASSERT_FALSE(config.get<bool>("server/mcp/enabled"));
    // Models startup recovering a restored main DB's old system_config_snapshot.
    ASSERT_TRUE(config.restoreSnapshot(archived));
    nlohmann::json clean;
    ASSERT_TRUE(mcp::resetRestoredAccess(config, [&](const auto& value) { clean = value; }));
    ASSERT_FALSE(mcp::restoreResetPending());
    ASSERT_EQ(clean["server"]["mcp"]["grants"][0]["token_hash"].get<std::string>(), std::string());
    ConfigManager disk(fs::absolute("config").string()); ASSERT_TRUE(disk.load()); ASSERT_FALSE(disk.get<bool>("server/mcp/enabled"));
}
TEST(BackupMcp, ResourceOnlyPartialRestoreDoesNotResetExistingAccess) {
    RestoreWorkspace f;
    ConfigManager config(fs::absolute("config").string()); ASSERT_TRUE(config.load());
    config.set<bool>("server/mcp/enabled", true); ASSERT_TRUE(config.save());
    auto selection = backup::Selection::full(); selection.config = false; selection.coreDatabase = false;
    writeFile("restore-pending/manifest.json", nlohmann::json{{"version", 4}, {"selection", selection.toJson()}}.dump());
    writeFile("restore-pending/data/decks/example.json", "{}");
    std::string notice; ASSERT_TRUE(backup::applyPendingRestore(notice));
    ASSERT_FALSE(mcp::restoreResetPending()); ASSERT_TRUE(config.load()); ASSERT_TRUE(config.get<bool>("server/mcp/enabled"));
}
TEST(BackupMcp, ActualConfigOrMainDatabaseTriggersProtectionEvenWithMisleadingSelection) {
    for (const auto& payload : {"config/server.json", "data/custom-main.db"}) {
        RestoreWorkspace f;
        auto selection = backup::Selection::full(); selection.config = false; selection.coreDatabase = false;
        writeFile("restore-pending/manifest.json", nlohmann::json{{"version", 4}, {"selection", selection.toJson()}}.dump());
        writeFile(fs::path("restore-pending") / payload, "{}");
        std::string notice; ASSERT_TRUE(backup::applyPendingRestore(notice));
        ASSERT_TRUE(mcp::restoreResetPending());
    }
}

TEST(BackupRestorePaths, RejectsWorkspaceParentNestedAndOutsideTargetsWithoutRemovingFiles) {
    RestoreWorkspace f;
    writeFile("data/state.txt", "keep");
    writeFile("nested/data/state.txt", "keep");
    writeFile("other/state.txt", "keep");
    writeFile(f.root / "outside/data/state.txt", "keep");
    std::string error;
    for (const auto& target : {fs::path("."), fs::path(".."), f.workspace.root_path(),
            fs::path("other"), fs::path("nested/data"), f.root / "outside/data"}) {
        ASSERT_FALSE(backup::clearForFullRestore(target, false, error));
        ASSERT_FALSE(error.empty());
    }
    ASSERT_TRUE(fs::is_regular_file("data/state.txt"));
    ASSERT_TRUE(fs::is_regular_file("nested/data/state.txt"));
    ASSERT_TRUE(fs::is_regular_file("other/state.txt"));
    ASSERT_TRUE(fs::is_regular_file(f.root / "outside/data/state.txt"));
}

TEST(BackupRestorePaths, RejectsLinksEvenWhenTraversalNormalizesBackIntoWorkspace) {
    RestoreWorkspace f;
    writeFile(f.root / "outside/state.txt", "keep");
    fs::create_directory("image");
    std::error_code ec;
    ASSERT_TRUE(createTestDirectoryLink(f.root / "outside", "data", ec));
    std::string error;
    ASSERT_FALSE(backup::clearForFullRestore("data", false, error));
    ASSERT_TRUE(fs::is_regular_file(f.root / "outside/state.txt"));
    ASSERT_TRUE(fs::remove("data")); // Remove only the test link, never its target.
    writeFile("data/state.txt", "keep");
    ASSERT_TRUE(createTestDirectoryLink(f.workspace / "image", "alias", ec));
    ASSERT_FALSE(static_cast<bool>(ec));
    ASSERT_FALSE(backup::clearForFullRestore("alias/../data", false, error));
    ASSERT_TRUE(fs::is_regular_file("data/state.txt"));
}

#ifdef _WIN32
TEST(BackupRestorePaths, WindowsShortAndLongNamesReferToTheSameWorkspace) {
    RestoreWorkspace f;
    const DWORD required = GetShortPathNameW(f.workspace.c_str(), nullptr, 0);
    ASSERT_TRUE(required > 0);
    std::wstring name(required, L'\0');
    const DWORD copied = GetShortPathNameW(f.workspace.c_str(), name.data(), required);
    ASSERT_TRUE(copied > 0 && copied < required);
    name.resize(copied);
    const fs::path alias(name);
    const auto real = fs::weakly_canonical(f.workspace);
    ASSERT_TRUE(fs::equivalent(alias, real));
    if (alias == real) {
        std::cout << "8.3 aliases unavailable on this volume; short-path check not exercised\n";
        return;
    }
    fs::current_path(alias);
    writeFile("data/state.txt", "replace");
    writeFile("data/logs/app/current.log", "keep");
    writeFile("config/settings.json", "replace");
    writeFile("image/picture.png", "replace");
    std::string error;
    ASSERT_TRUE(backup::clearForFullRestore("data", true, error));
    ASSERT_TRUE(backup::clearForFullRestore("config", false, error));
    ASSERT_TRUE(backup::clearForFullRestore("image", false, error));
    ASSERT_FALSE(fs::exists("data/state.txt"));
    ASSERT_TRUE(fs::is_regular_file("data/logs/app/current.log"));
    ASSERT_TRUE(fs::is_empty("config"));
    ASSERT_TRUE(fs::is_empty("image"));
    // Also cover an absolute short-path argument while the CWD uses long names.
    fs::current_path(real);
    writeFile("data/state.txt", "replace again");
    ASSERT_TRUE(backup::clearForFullRestore(alias / "data", true, error));
    ASSERT_FALSE(fs::exists("data/state.txt"));
    ASSERT_TRUE(fs::is_regular_file("data/logs/app/current.log"));
}
#endif

TEST(BackupSelection, DefaultsKeepImportantDataButSkipBulkyMedia) {
    const backup::Selection selection;
    ASSERT_TRUE(selection.config);
    ASSERT_TRUE(selection.coreDatabase);
    ASSERT_TRUE(selection.characterCards);
    ASSERT_TRUE(selection.chatHistory);
    ASSERT_TRUE(selection.gameLogs);
    ASSERT_FALSE(selection.runtimeLogs);
    ASSERT_FALSE(selection.auditLogs);
    ASSERT_FALSE(selection.uploadedAssets);
    ASSERT_FALSE(selection.resourceImages);
    ASSERT_FALSE(selection.gameLogImages);
    ASSERT_FALSE(selection.chatMedia);
    ASSERT_FALSE(selection.complete());
    ASSERT_TRUE(backup::Selection::full().complete());
}

TEST(BackupSelection, ExpandsLegacyBroadCategories) {
    const auto selection = backup::Selection::fromJson({
        {"config", true}, {"databases", true}, {"logs", false},
        {"resources", false}, {"plugins", true}, {"media", false},
    });
    ASSERT_TRUE(selection.coreDatabase);
    ASSERT_TRUE(selection.characterCards);
    ASSERT_TRUE(selection.chatHistory);
    ASSERT_TRUE(selection.gameLogs);       // old databases copied every *.db, including logs.db
    ASSERT_FALSE(selection.runtimeLogs);
    ASSERT_FALSE(selection.auditLogs);
    ASSERT_FALSE(selection.decks);
    ASSERT_TRUE(selection.jsPlugins);
    ASSERT_TRUE(selection.luaMods);
    ASSERT_FALSE(selection.gameLogImages);
    ASSERT_FALSE(selection.chatMedia);
}

TEST(BackupSelection, FineGrainedKeysOverrideLegacyValues) {
    const auto selection = backup::Selection::fromJson({
        {"databases", true}, {"logs", true}, {"media", true},
        {"gameLogs", false}, {"runtimeLogs", false}, {"auditLogs", false}, {"gameLogImages", false},
    });
    ASSERT_FALSE(selection.gameLogs);
    ASSERT_FALSE(selection.runtimeLogs);
    ASSERT_FALSE(selection.auditLogs);
    ASSERT_FALSE(selection.gameLogImages);
    ASSERT_TRUE(selection.chatMedia);
}

TEST(BackupCopy, FullTreeSkipsBackupsStore) {
    const fs::path root = tempRoot("backup_skip");
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path data = root / "data", stage = root / "stage";
    writeFile(data / "keep.txt", "keep");
    writeFile(data / "backups" / "old.zip", "zip");
    writeFile(data / "backups" / "nested" / "x", "x");
    writeFile(data / "logs" / "app.log", "log");

    std::string error;
    ASSERT_TRUE(backup::copyTree(data, stage, error, true));
    ASSERT_TRUE(fs::exists(stage / "keep.txt"));
    ASSERT_TRUE(fs::exists(stage / "logs" / "app.log"));
    ASSERT_FALSE(fs::exists(stage / "backups"));
    fs::remove_all(root, ec);
}

TEST(BackupCopy, NonSkippingTreeKeepsBackups) {
    const fs::path root = tempRoot("backup_keep");
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path data = root / "data", stage = root / "stage";
    writeFile(data / "keep.txt", "keep");
    writeFile(data / "backups" / "old.zip", "zip");

    std::string error;
    ASSERT_TRUE(backup::copyTree(data, stage, error, false));
    ASSERT_TRUE(fs::exists(stage / "keep.txt"));
    ASSERT_TRUE(fs::exists(stage / "backups" / "old.zip"));
    fs::remove_all(root, ec);
}

TEST(BackupCopy, SingleFileCopy) {
    const fs::path root = tempRoot("backup_file");
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path src = root / "src" / "a.bin", dst = root / "dst" / "a.bin";
    writeFile(src, "hello");
    std::string error;
    ASSERT_TRUE(backup::copyItem(src, dst, error));
    ASSERT_TRUE(fs::exists(dst));
    fs::remove_all(root, ec);
}

TEST(BackupCopy, FlatFileFilterSeparatesTranscriptAndCrashLogs) {
    const fs::path root = tempRoot("backup_log_filter");
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path logs = root / "logs";
    writeFile(logs / "q_123_campaign.txt", "transcript");
    writeFile(logs / "crash_20260101.txt", "crash");
    writeFile(logs / "app" / "dice.log", "runtime");

    std::string error;
    ASSERT_TRUE(backup::copyFlatFiles(logs, root / "transcripts", error,
        [](const fs::path& path) { return path.filename().string().rfind("crash_", 0) != 0; }));
    ASSERT_TRUE(backup::copyFlatFiles(logs, root / "runtime", error,
        [](const fs::path& path) { return path.filename().string().rfind("crash_", 0) == 0; }));
    ASSERT_TRUE(fs::exists(root / "transcripts" / "q_123_campaign.txt"));
    ASSERT_FALSE(fs::exists(root / "transcripts" / "crash_20260101.txt"));
    ASSERT_TRUE(fs::exists(root / "runtime" / "crash_20260101.txt"));
    ASSERT_FALSE(fs::exists(root / "runtime" / "q_123_campaign.txt"));
    ASSERT_FALSE(fs::exists(root / "transcripts" / "app"));
    fs::remove_all(root, ec);
}

TEST(BackupCopy, SkipsInstanceLockFile) {
    const fs::path root = tempRoot("backup_lockfile");
    std::error_code ec;
    fs::remove_all(root, ec);
    const fs::path data = root / "data", stage = root / "stage";
    writeFile(data / ".instance.lock", "pid");
    writeFile(data / "keep.txt", "keep");

    std::string error;
    ASSERT_TRUE(backup::copyTree(data, stage, error, true));
    ASSERT_TRUE(fs::exists(stage / "keep.txt"));
    ASSERT_FALSE(fs::exists(stage / ".instance.lock"));
    fs::remove_all(root, ec);
}

TEST(BackupLock, SerializesBackupRuns) {
    ASSERT_TRUE(backup::beginBackup());
    ASSERT_FALSE(backup::beginBackup());   // a second concurrent run is rejected
    backup::endBackup();
    ASSERT_TRUE(backup::beginBackup());
    backup::endBackup();
}

namespace {
std::string migrationZip(std::initializer_list<std::string> names) {
    mz_zip_archive zip{};
    if (!mz_zip_writer_init_heap(&zip, 0, 0)) throw std::runtime_error("init zip");
    for (const auto& name : names)
        if (!mz_zip_writer_add_mem(&zip, name.c_str(), "{}", 2, MZ_DEFAULT_COMPRESSION))
            throw std::runtime_error("write zip");
    void* bytes = nullptr;
    size_t length = 0;
    if (!mz_zip_writer_finalize_heap_archive(&zip, &bytes, &length)) throw std::runtime_error("finish zip");
    std::string data(static_cast<char*>(bytes), length);
    mz_free(bytes);
    mz_zip_writer_end(&zip);
    return data;
}
bool rejectedUpload(auto action) {
    try { action(); } catch (const std::exception&) { return true; }
    return false;
}
}

TEST(LegacyArchive, DetectsWrappedAndFlatDataAndCleansUp) {
    legacy_archive::Uploads uploads;
    for (const bool seal : {false, true}) {
        const std::string marker = seal ? "serve.yaml" : "conf/CustomMsg.json";
        for (const auto& prefix : std::vector<std::string>{"", seal ? "default/" : "DiceQQ/",
                  seal ? "整包/seal/data/default/" : "整包/Dice/data/DiceData/"}) {
            auto data = migrationZip({prefix + marker, "program.exe", "__MACOSX/" + marker});
            const auto id = uploads.append("", data.size(), 0, data.substr(0, 7));
            ASSERT_TRUE(rejectedUpload([&]{ uploads.take(id); }));
            ASSERT_TRUE(rejectedUpload([&]{ uploads.append(id, data.size(), 8, "x"); }));
            ASSERT_EQ(id, uploads.append(id, data.size(), 7, data.substr(7)));
            auto upload = uploads.take(id);
            ASSERT_TRUE(rejectedUpload([&]{ uploads.take(id); }));
            const auto root = upload->extract(seal);
            ASSERT_EQ(readFile(root / marker), std::string("{}"));
            const auto key = migration_resources::sourceIdentity(root, root / marker, upload->identity);
            upload.reset();
            ASSERT_FALSE(fs::exists(root));
            auto again = uploads.take(uploads.append("", data.size(), 0, data));
            const auto next = again->extract(seal);
            ASSERT_EQ(key, migration_resources::sourceIdentity(next, next / marker, again->identity));
        }
    }
}

TEST(LegacyArchive, PrefersDataOverLauncherAssetsAndIgnoresPluginDatabases) {
    legacy_archive::Uploads uploads;
    const auto dice = migrationZip({"app/image/logo.png", "app/DiceQQ/conf/CustomMsg.json"});
    auto old = uploads.take(uploads.append("", dice.size(), 0, dice));
    ASSERT_TRUE(old->extract(false).filename() == "DiceQQ");
    const auto seal = migrationZip({"data/default/serve.yaml", "data/default/scripts/example/data.db"});
    auto instance = uploads.take(uploads.append("", seal.size(), 0, seal));
    ASSERT_TRUE(instance->extract(true).filename() == "default");
}

TEST(LegacyArchive, RefusesWrongTypeMultipleRootsInvalidAndUnsafeArchives) {
    legacy_archive::Uploads uploads;
    auto rejected = [&](bool seal, const std::string& bytes) {
        auto upload = uploads.take(uploads.append("", bytes.size(), 0, bytes));
        return rejectedUpload([&]{ upload->extract(seal); });
    };
    ASSERT_TRUE(rejected(true, migrationZip({"user/UserConf.dat"})));
    ASSERT_TRUE(rejected(false, migrationZip({"data/default/serve.yaml"})));
    ASSERT_TRUE(rejected(false, migrationZip({"one/user/UserConf.dat", "two/conf/CustomHelp.json"})));
    ASSERT_TRUE(rejected(true, migrationZip({"one/data.db", "two/data.db"})));
    ASSERT_TRUE(rejected(true, migrationZip({"default/data.db", "default/backup/default/data.db"})));
    ASSERT_TRUE(rejected(false, migrationZip({"user/UserConf.dat", "../escape.txt"})));
    ASSERT_TRUE(rejected(true, migrationZip({"serve.yaml", "sub/../file"})));
    ASSERT_TRUE(rejected(true, "not a ZIP"));
    ASSERT_TRUE(rejectedUpload([&]{ uploads.append("", legacy_archive::maxUpload + 1, 0, "x"); }));
    const auto id = uploads.append("", 5, 0, "a");
    uploads.expire(legacy_archive::Clock::now() + std::chrono::minutes(16));
    ASSERT_TRUE(rejectedUpload([&]{ uploads.append(id, 5, 1, "b"); }));
    RestoreWorkspace f;
    writeFile(f.workspace / "limited.zip", migrationZip({"data.db"}));
    constexpr backup::ZipLimits tiny{1, 1};
    ASSERT_NE(backup::zipExtract("limited.zip", "limited", &tiny).exitCode, 0);
}

TEST(BackupArchive, ExtractsWindowsGbkNamesAndJsonAsUtf8) {
    RestoreWorkspace f;
    const std::string gbkName = "\xCB\xFE\xC2\xDE\xC5\xC6";  // 塔罗牌
    const std::string gbkFile = "data/" + gbkName + ".json";
    const std::string gbkJson = "{\"" + gbkName + "\":[\"a\"]}";
    mz_zip_archive zip{};
    ASSERT_TRUE(mz_zip_writer_init_heap(&zip, 0, 0));
    ASSERT_TRUE(mz_zip_writer_add_mem(&zip, gbkFile.c_str(), gbkJson.data(), gbkJson.size(), MZ_DEFAULT_COMPRESSION));
    void* raw = nullptr;
    size_t length = 0;
    ASSERT_TRUE(mz_zip_writer_finalize_heap_archive(&zip, &raw, &length));
    {
        std::ofstream out("gbk.zip", std::ios::binary);
        out.write(static_cast<char*>(raw), static_cast<std::streamsize>(length));
    }
    mz_free(raw);
    mz_zip_writer_end(&zip);
    const auto extracted = backup::zipExtract("gbk.zip", "restored");
    if (extracted.exitCode != 0) std::cerr << extracted.output << '\n';
    ASSERT_EQ(extracted.exitCode, 0);
    const auto expected = fs::path("restored") / "data" / migration_resources::fromUtf8("塔罗牌.json");
    ASSERT_TRUE(fs::is_regular_file(expected));
    ASSERT_EQ(readFile(expected), std::string("{\"塔罗牌\":[\"a\"]}"));
}

TEST(BackupArchive, ExtractsBinaryDeckWithoutTreatingItAsGbkText) {
    RestoreWorkspace f;
    const std::string zipBytes = "PK\x03\x04 binary-deck-not-gbk \xFF\xFE\xB5";
    mz_zip_archive zip{};
    ASSERT_TRUE(mz_zip_writer_init_heap(&zip, 0, 0));
    ASSERT_TRUE(mz_zip_writer_add_mem(&zip, "manifest.json", "{}", 2, MZ_DEFAULT_COMPRESSION));
    ASSERT_TRUE(mz_zip_writer_add_mem(&zip, "data/decks/pack.deck", zipBytes.data(), zipBytes.size(),
                                      MZ_DEFAULT_COMPRESSION));
    void* raw = nullptr;
    size_t length = 0;
    ASSERT_TRUE(mz_zip_writer_finalize_heap_archive(&zip, &raw, &length));
    {
        std::ofstream out("binary-deck.zip", std::ios::binary);
        out.write(static_cast<char*>(raw), static_cast<std::streamsize>(length));
    }
    mz_free(raw);
    mz_zip_writer_end(&zip);
    const auto extracted = backup::zipExtract("binary-deck.zip", "restored-deck");
    if (extracted.exitCode != 0) std::cerr << extracted.output << '\n';
    ASSERT_EQ(extracted.exitCode, 0);
    ASSERT_EQ(readFile(fs::path("restored-deck") / "data" / "decks" / "pack.deck"), zipBytes);
}

TEST(BackupArchive, InProcessZipRoundtripDoesNotNeedSystemZip) {
    RestoreWorkspace f;
    writeFile("stage/manifest.json", "{\"format\":\"dice-next-backup\"}");
    writeFile("stage/config/settings.json", "cfg");
    writeFile("stage/data/keep.txt", "keep");
    writeFile("stage/image/picture.png", "png");
    const auto packed = backup::runArchive(backup::archiveCreateCommand("stage", "out.zip"));
    ASSERT_EQ(packed.exitCode, 0);
    ASSERT_TRUE(fs::is_regular_file("out.zip"));
    const auto listed = backup::runArchive(backup::archiveListCommand("out.zip"));
    ASSERT_EQ(listed.exitCode, 0);
    auto names = listed.output;
    std::replace(names.begin(), names.end(), '\\', '/');
    ASSERT_TRUE(names.find("manifest.json") != std::string::npos);
    ASSERT_TRUE(names.find("data/keep.txt") != std::string::npos);
    ASSERT_TRUE(names.find("config/settings.json") != std::string::npos);
    ASSERT_TRUE(names.find("image/picture.png") != std::string::npos);
    ASSERT_TRUE(names.find("data/backups/") == std::string::npos);
    const auto manifest = backup::runArchive(backup::archiveManifestCommand("out.zip"));
    ASSERT_EQ(manifest.exitCode, 0);
    ASSERT_TRUE(manifest.output.find("dice-next-backup") != std::string::npos);
    ASSERT_EQ(backup::runArchive(backup::archiveExtractCommand("out.zip", "restored")).exitCode, 0);
    ASSERT_EQ(readFile("restored/data/keep.txt"), std::string("keep"));
    ASSERT_EQ(readFile("restored/config/settings.json"), std::string("cfg"));
    ASSERT_EQ(readFile("restored/image/picture.png"), std::string("png"));
}

TEST(BackupLock, TransientLockCodesAreDetected) {
#ifdef _WIN32
    std::error_code ec(32, std::generic_category());
    ASSERT_TRUE(backup::transientLock(ec));
    std::error_code ec2(33, std::generic_category());
    ASSERT_TRUE(backup::transientLock(ec2));
    std::error_code ec3(2, std::generic_category());
    ASSERT_FALSE(backup::transientLock(ec3));
#else
    std::error_code ec(32, std::generic_category());
    ASSERT_FALSE(backup::transientLock(ec));
#endif
}

TEST(BackupSelection, OpenOpqIsOptionalAndOldFullSnapshotsRemainFull) {
    using backup::Selection;
    ASSERT_FALSE(Selection{}.openopq);
    auto full = Selection::full().toJson();
    ASSERT_TRUE(full.at("openopq").get<bool>());
    full.erase("openopq");
    ASSERT_TRUE(Selection::fromJson(full).complete());
    full["openopq"] = false;
    ASSERT_FALSE(Selection::fromJson(full).complete());
    auto partial = Selection::fromJson({{"openopq", true}, {"config", false}});
    ASSERT_TRUE(Selection::fromJson(partial.toJson()).openopq);
    ASSERT_FALSE(partial.complete());
}

TEST(BackupArchive, OpenOpqIncludesOnlyDeviceAndPersistentLoginData) {
    RestoreWorkspace f;
    fs::create_directories("data");
    Database db;
    ASSERT_TRUE(db.open("data/dice.db"));
    ASSERT_TRUE(backup::openopqAdapterIds(db).empty());
    for (int id : {42, 55, 71}) {
        AdapterRow row;
        row.id = id;
        row.type = static_cast<int>(id == 71 ? AdapterType::kMilky : AdapterType::kOpenOPQ);
        row.enabled = id != 55;
        db.getStorage()->replace(row);
    }
    ASSERT_EQ(backup::openopqAdapterIds(db).size(), 2u);
    writeFile("data/openopq/71/data/devices/12345.json", "other-adapter");
    writeFile("data/openopq/88/data/devices/12345.json", "deleted-adapter");
    writeFile("data/custom-export.txt", "extra");
    const fs::path root = "data/openopq/42";
    const auto devices = root / "data/devices";
    const auto logins = root / "data/qq-logins";
    writeFile(devices / "12345.json", "device");
    writeFile(logins / "state.key", "fake-key");
    writeFile(logins / "12345-example.enc", "fake-record");
    writeFile("data/openopq/55/data/devices/67890.json", "second");
    writeFile(root / "Config.json", "generated");
    writeFile(root / "openopq.log", "log");
    writeFile(root / "data/console-key.txt", "bootstrap");
    writeFile(root / "data/login-qr.png", "qr");
    writeFile(logins / ".login-in-progress", "temporary");
    writeFile("runtime/openopq/v1.0/openopq", "binary");
    std::string error;
    fs::path archive;
    for (int mode = 0; mode < 3; ++mode) {
        auto selection = backup::Selection::full();
        if (mode == 1) selection.openopq = false;
        if (mode == 2) {
            auto onlyLogin = selection.toJson();
            for (auto& [key, value] : onlyLogin.items()) value = key == "openopq";
            selection = backup::Selection::fromJson(onlyLogin);
        }
        ASSERT_TRUE(backup::createArchive(db, "config/server.json", archive, error, selection));
#if !defined(_WIN32)
        if (selection.openopq) {
            ASSERT_TRUE(fs::status(archive).permissions() == (fs::perms::owner_read | fs::perms::owner_write));
        }
#endif
        ASSERT_TRUE(backup::stageRestoreArchive(archive, error));
        fs::remove(archive);
        const fs::path stage = "restore-pending";
        ASSERT_FALSE(fs::exists(stage / "data/openopq/71"));
        ASSERT_FALSE(fs::exists(stage / "data/openopq/88"));
        if (mode == 1) {
            ASSERT_EQ(readFile(stage / "data/custom-export.txt"), std::string("extra"));
            ASSERT_FALSE(fs::exists(stage / "data/openopq"));
            continue;
        }
        ASSERT_EQ(readFile(stage / devices / "12345.json"), std::string("device"));
        ASSERT_EQ(readFile(stage / logins / "state.key"), std::string("fake-key"));
        ASSERT_EQ(readFile(stage / logins / "12345-example.enc"), std::string("fake-record"));
        ASSERT_EQ(readFile(stage / "data/openopq/55/data/devices/67890.json"), std::string("second"));
        ASSERT_FALSE(fs::exists(stage / root / "Config.json"));
        ASSERT_FALSE(fs::exists(stage / root / "openopq.log"));
        ASSERT_FALSE(fs::exists(stage / root / "data/console-key.txt"));
        ASSERT_FALSE(fs::exists(stage / root / "data/login-qr.png"));
        ASSERT_FALSE(fs::exists(stage / logins / ".login-in-progress"));
        ASSERT_FALSE(fs::exists(stage / "runtime"));
        if (mode == 2) ASSERT_FALSE(fs::exists(stage / "data/dice.db"));
    }
    db.close();
    writeFile(devices / "12345.json", "changed");
    ASSERT_TRUE(backup::applyPendingRestore(error));
    ASSERT_EQ(readFile(devices / "12345.json"), std::string("device"));
    ASSERT_EQ(readFile(root / "Config.json"), std::string("generated"));
#if !defined(_WIN32)
    ASSERT_TRUE(fs::status(logins / "state.key").permissions() == (fs::perms::owner_read | fs::perms::owner_write));
#endif
}

TEST(BackupCopy, OpenOpqRejectsLinkedAccountDirectories) {
    RestoreWorkspace f;
    fs::create_directories("data/openopq");
    writeFile("external/data/devices/12345.json", "private");
    std::error_code ec;
    ASSERT_TRUE(createTestDirectoryLink(fs::absolute("external"), "data/openopq/11", ec));
    std::string error;
    ASSERT_FALSE(backup::copyOpenopqData("data/openopq", "stage/openopq", {11}, error));
    ASSERT_FALSE(fs::exists("stage/openopq/11/data/devices/12345.json"));
}
