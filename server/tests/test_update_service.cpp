#include "test_framework.h"
#include "test_watchdog.h"
#include "../src/common/subprocess.h"
#include "../src/common/version.h"
#include "../src/common/update_schedule.h"
#include "../src/common/utils.h"
#include "../src/service/update_service.h"
#include "../src/service/update_notes.h"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <iomanip>
#include <sstream>
#include <mutex>
#include <regex>
#include <thread>
#include <openssl/evp.h>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

using namespace dice::update;

namespace {

std::string validManifest() {
    return R"json({
        "schema": 1,
        "repository": "DiceZone/Dice-Next",
        "tag": "v3.0.0-beta.900",
        "version": "3.0.0",
        "build": 900,
        "prerelease": true,
        "published_at": "2026-08-27T00:00:00Z",
        "release_url": "https://github.com/DiceZone/Dice-Next/releases/tag/v3.0.0-beta.900",
        "assets": [
            {
                "os": "windows",
                "arch": "amd64",
                "name": "DiceNext-beta-3.0.0(900)-windows-amd64.zip",
                "sha256": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef",
                "size": 123456
            },
            {
                "os": "linux",
                "arch": "arm64",
                "name": "DiceNext-beta-3.0.0(900)-linux-arm64.tar.gz",
                "sha256": "abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789",
                "size": 654321
            }
        ]
    })json";
}

std::string validManifestForCurrentPlatform() {
    auto manifest = nlohmann::json::parse(validManifest());
    auto asset = manifest["assets"][0];
    manifest["assets"] = nlohmann::json::array({std::move(asset)});
    manifest["assets"][0]["os"] = currentOs();
    manifest["assets"][0]["arch"] = currentArch();
    return manifest.dump();
}

class ScopedCurrentPath {
public:
    explicit ScopedCurrentPath(const std::filesystem::path& next)
        : previous_(std::filesystem::current_path()) {
        std::filesystem::current_path(next);
    }
    ~ScopedCurrentPath() {
        std::error_code ignored;
        std::filesystem::current_path(previous_, ignored);
    }

private:
    std::filesystem::path previous_;
};

bool waitUntil(const std::function<bool()>& predicate,
               std::chrono::milliseconds timeout = std::chrono::seconds(2)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return predicate();
}

class DownloadFixture {
public:
    DownloadFixture() : root(std::filesystem::temp_directory_path() /
        ("dice_next_download_" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()))) {
        std::filesystem::create_directories(root);
        current_ = std::make_unique<ScopedCurrentPath>(root);
    }
    ~DownloadFixture() {
        current_.reset();
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
    std::filesystem::path root;
private:
    std::unique_ptr<ScopedCurrentPath> current_;
};

std::string downloadManifest() {
    auto manifest = nlohmann::json::parse(validManifestForCurrentPlatform());
    manifest["version"] = "99.0.0";
    manifest["tag"] = "v99.0.0-beta.900";
    auto& asset = manifest["assets"][0];
    asset["name"] = "test-update.zip";
    asset["size"] = 3;
    asset["sha256"] = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"; // abc
    return manifest.dump();
}

void writeResponse(const std::filesystem::path& output, const std::string& text) {
    std::filesystem::create_directories(output.parent_path());
    std::ofstream(output, std::ios::binary) << text;
}

DownloadPolicy quickDownloadPolicy() {
    return {std::chrono::milliseconds(80), std::chrono::milliseconds(500), std::chrono::milliseconds(5)};
}

bool downloadFinished(UpdateService& service) {
    const auto phase = service.status().value("phase", std::string());
    return phase == "error" || phase == "cancelled" || phase == "downloaded" || phase == "staged";
}

class ScheduledUpdateFixture : public DownloadFixture {
public:
    ScheduledUpdateFixture() : timezone_(dice::utils::timezoneOffsetMinutes()) {
#if defined(_WIN32)
        wchar_t value[32768]{};
        if (GetEnvironmentVariableW(L"DICENEXT_MANAGED", value, 32768) > 0) previous_ = value;
        SetEnvironmentVariableW(L"DICENEXT_MANAGED", L"1");
        dice::utils::setTimezoneOffset(480);
        writeResponse(root / "dice-next.exe", "test fixture, never executed");
        writeResponse(root / "app" / "dice-next-core.exe", "test fixture, never executed");
#else
        for (const auto* name : {"DICENEXT_MANAGED", "DICENEXT_MANAGER_PID"}) {
            const char* value = std::getenv(name);
            environment_.push_back({name, value ? std::optional<std::string>(value) : std::nullopt});
        }
        ::setenv("DICENEXT_MANAGED", "1", 1);
        ::setenv("DICENEXT_MANAGER_PID", std::to_string(::getppid()).c_str(), 1);
        for (const auto* file : {"dice-next", "dice-next-server"}) {
            writeResponse(root / file, "test fixture, never executed");
            std::filesystem::permissions(root / file, std::filesystem::perms::owner_all);
        }
        dice::utils::setTimezoneOffset(480);
#endif
        writeResponse(root / "updates" / "pending" / kUpdateHoldFile, "held");
        writeResponse(root / "updates" / "pending" / "update.json", nlohmann::json{
            {"schema", 1}, {"tag", "v99.0.0-beta.900"}, {"version", "99.0.0"}, {"build", 900},
            {"install_plan_enabled", true}
        }.dump());
    }
    ~ScheduledUpdateFixture() {
#if defined(_WIN32)
        SetEnvironmentVariableW(L"DICENEXT_MANAGED", previous_.empty() ? nullptr : previous_.c_str());
#else
        for (const auto& [name, value] : environment_) {
            if (value) ::setenv(name.c_str(), value->c_str(), 1); else ::unsetenv(name.c_str());
        }
#endif
        dice::utils::setTimezoneOffset(timezone_);
    }
    void configure(dice::ConfigManager& config) {
        config.set<bool>("update/auto_check", false);
        config.set<std::string>("update/source", "direct");
        config.set<std::string>("update/auto_action", "install");
        config.set<bool>("update/scheduled_install", true);
        config.set<std::string>("update/install_time", "04:00");
    }
private:
    int timezone_;
#if defined(_WIN32)
    std::wstring previous_;
#else
    std::vector<std::pair<std::string, std::optional<std::string>>> environment_;
#endif
};

}  // namespace

TEST(UpdateSchedule, ValidatesTimeAndUsesNextServerLocalOccurrence) {
    for (const auto* time : {"00:00", "04:00", "23:59"}) ASSERT_TRUE(validInstallTime(time));
    for (const auto* time : {"4:00", "24:00", "04:60", "-1:00", "04:00:00", "０４:００", ""})
        ASSERT_FALSE(validInstallTime(time));
    ASSERT_EQ(nextInstallTime(86400 + 19 * 3600, 480, "04:00"), 86400 + 20 * 3600);
    ASSERT_EQ(nextInstallTime(86400 + 20 * 3600, 480, "04:00"), 2 * 86400 + 20 * 3600);
    ASSERT_EQ(nextInstallTime(86400 + 21 * 3600, 480, "04:00"), 2 * 86400 + 20 * 3600);
    ASSERT_EQ(nextInstallTime(86400 + 7 * 3600, -210, "04:00"), 86400 + 7 * 3600 + 1800);
    ASSERT_EQ(nextInstallTime(86400, 345, "00:00"), 2 * 86400 - 345 * 60);
    ASSERT_EQ(nextInstallTime(-60, 0, "00:00"), 0);
    ASSERT_EQ(nextInstallTime(100, 0, "24:00"), 0);
}

TEST(UpdateSchedule, LauncherGateHoldsNewPackagesButPreservesLegacyBehavior) {
    DownloadFixture fixture;
    const auto stage = fixture.root / "updates" / "pending";
    std::filesystem::create_directories(stage);
    ASSERT_FALSE(pendingUpdateHeld(stage));
    writeResponse(stage / kUpdateHoldFile, "held");
    ASSERT_TRUE(pendingUpdateHeld(stage));
    ASSERT_FALSE(pendingUpdateMayApply(stage));
    writeResponse(stage / kUpdateInstallOnRestartFile, "automatic installation enabled");
    ASSERT_TRUE(pendingUpdateMayApply(stage));
    std::filesystem::remove(stage / kUpdateInstallOnRestartFile);
    ASSERT_FALSE(pendingUpdateMayApply(stage));
    std::filesystem::remove(stage / kUpdateHoldFile);
    ASSERT_FALSE(pendingUpdateHeld(stage));
    ASSERT_TRUE(pendingUpdateMayApply(stage));
}

TEST(UpdateSchedule, DefaultsAreOptInAndInvalidSettingsAreRejected) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    UpdateService service(config, [] {}, {}, ContainerEnvironment{true, "docker", "test"});
    ASSERT_FALSE(service.status()["settings"]["scheduledInstall"].get<bool>());
    ASSERT_EQ(service.status()["settings"]["installTime"].get<std::string>(), "04:00");
    ASSERT_FALSE(service.status()["scheduledInstallSupported"].get<bool>());
    std::string error;
    for (const auto& values : {nlohmann::json{{"installTime", "24:00"}},
                              nlohmann::json{{"installTime", 400}},
                              nlohmann::json{{"scheduledInstall", "true"}},
                              nlohmann::json{{"scheduledInstall", true}}}) {
        ASSERT_FALSE(service.updateSettings(values, error));
        ASSERT_FALSE(error.empty());
    }
    ASSERT_EQ(service.status()["settings"]["installTime"].get<std::string>(), "04:00");
}

TEST(UpdateSchedule, PersistsAcrossRestartAndInstallsOnceAtDeadlineEvenWithoutAutoCheck) {
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    ASSERT_TRUE(config.save());
    std::atomic<std::int64_t> clock{86400 + 19 * 3600};
    std::atomic<int> restarts{0};
    std::int64_t due = 0;
    {
        UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{}, {}, {}, [&] { return clock.load(); });
        due = service.status()["scheduledInstallAt"].get<std::int64_t>();
        ASSERT_EQ(due, 86400 + 20 * 3600);
        ASSERT_EQ(service.status()["phase"].get<std::string>(), "scheduled");
        service.tick();
        ASSERT_EQ(restarts.load(), 0);
        ASSERT_TRUE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
    }
    clock += 120;
    dice::ConfigManager restored((fixture.root / "config").string());
    ASSERT_TRUE(restored.load());
    UpdateService service(restored, [&] { ++restarts; }, {}, ContainerEnvironment{}, {}, {}, [&] { return clock.load(); });
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), due);
    clock = due - 1;
    service.tick();
    ASSERT_EQ(restarts.load(), 0);
    clock = due;
    service.tick();
    ASSERT_TRUE(waitUntil([&] { return restarts.load() == 1; }));
    ASSERT_FALSE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
    service.tick();
    ASSERT_EQ(restarts.load(), 1);
}

TEST(UpdateSchedule, CancellingOrChangingStrategyHoldsPackageAndReschedulingUsesNewTime) {
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    std::atomic<std::int64_t> clock{86400 + 19 * 3600};
    std::atomic<int> restarts{0};
    UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{}, {}, {}, [&] { return clock.load(); });
    std::string error;
    ASSERT_TRUE(service.updateSettings({{"installTime", "05:15"}}, error));
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), 86400 + 21 * 3600 + 15 * 60);
    ASSERT_TRUE(service.updateSettings({{"scheduledInstall", false}}, error));
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), 0);
    clock = 3 * 86400;
    service.tick();
    ASSERT_EQ(restarts.load(), 0);
    ASSERT_TRUE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
    ASSERT_EQ(service.status()["phase"].get<std::string>(), "staged");
    ASSERT_TRUE(pendingUpdateMayApply(fixture.root / "updates" / "pending"));
    ASSERT_TRUE(service.updateSettings({{"scheduledInstall", true}}, error));
    ASSERT_TRUE(service.status()["scheduledInstallAt"].get<std::int64_t>() > clock.load());
    ASSERT_TRUE(service.updateSettings({{"autoAction", "notify"}}, error));
    ASSERT_FALSE(pendingUpdateMayApply(fixture.root / "updates" / "pending"));
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), 0);
    service.tick();
    ASSERT_EQ(restarts.load(), 0);
}

TEST(UpdateSchedule, TimezoneChangeReschedulesAndManualInstallCanBypassDeadline) {
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    std::atomic<int> restarts{0};
    UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{}, {}, {}, [] { return 86400 + 19 * 3600; });
    dice::utils::setTimezoneOffset(0);
    service.tick();
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), 2 * 86400 + 4 * 3600);
    std::string error;
    ASSERT_TRUE(service.requestInstall(error));
    ASSERT_FALSE(service.requestInstall(error));
    ASSERT_TRUE(waitUntil([&] { return restarts.load() == 1; }));
    ASSERT_FALSE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
}

TEST(UpdateSchedule, ChecksDoNotRedownloadAnAlreadyScheduledRelease) {
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    std::atomic<int> downloads{0};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck&) {
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, downloadManifest());
            return true;
        }
        ++downloads;
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, {}, [] { return 86400 + 19 * 3600; });
    const auto due = service.status()["scheduledInstallAt"].get<std::int64_t>();
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["checkedAt"].get<std::int64_t>() > 0; }));
    ASSERT_EQ(downloads.load(), 0);
    ASSERT_EQ(service.status()["phase"].get<std::string>(), "scheduled");
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), due);
}

TEST(UpdateSchedule, CorruptMetadataAndStalePackagesNeverAutoInstall) {
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    std::atomic<int> restarts{0};
    writeResponse(fixture.root / "updates" / "pending" / "update.json", "not json");
    {
        UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{});
        service.tick();
        ASSERT_EQ(service.status()["phase"].get<std::string>(), "error");
        ASSERT_EQ(restarts.load(), 0);
        ASSERT_TRUE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
    }
    writeResponse(fixture.root / "updates" / "pending" / "update.json", nlohmann::json{
        {"tag", dice::releaseTag()}, {"version", dice::versionString()}, {"build", dice::buildNumber()}
    }.dump());
    UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{});
    service.tick();
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), 0);
    ASSERT_EQ(restarts.load(), 0);
}

TEST(UpdateSchedule, InterruptedOrCancelledPreparationIsNotAutomaticallyArmedOnRestart) {
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    writeResponse(fixture.root / "updates" / "pending" / "update.json", nlohmann::json{
        {"tag", "v99.0.0-beta.900"}, {"version", "99.0.0"}, {"build", 900},
        {"install_plan_enabled", false}
    }.dump());
    std::atomic<int> restarts{0};
    UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{});
    service.tick();
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), 0);
    ASSERT_EQ(service.status()["phase"].get<std::string>(), "staged");
    ASSERT_EQ(restarts.load(), 0);
    ASSERT_TRUE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
}

TEST(UpdateSchedule, EveryStartupCanApplyScheduledPackageAndChangingStrategyRevokesPermission) {
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    const auto pending = fixture.root / "updates" / "pending";
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, {}, {}, [] { return 86400 + 19 * 3600; });
    ASSERT_TRUE(service.status()["scheduledInstallAt"].get<std::int64_t>() > 86400 + 19 * 3600);
    ASSERT_TRUE(pendingUpdateHeld(pending));
    ASSERT_TRUE(pendingUpdateMayApply(pending)); // Launcher applies even before the proactive restart time.
    std::string error;
    ASSERT_TRUE(service.updateSettings({{"autoAction", "download"}}, error));
    ASSERT_FALSE(pendingUpdateMayApply(pending));
    ASSERT_TRUE(service.updateSettings({{"autoAction", "install"}}, error));
    ASSERT_TRUE(pendingUpdateMayApply(pending));
    ASSERT_TRUE(service.updateSettings({{"autoAction", "notify"}}, error));
    ASSERT_FALSE(pendingUpdateMayApply(pending));
}

TEST(UpdateSchedule, ExplicitScheduleAlsoHoldsLegacyStagedPackage) {
    ScheduledUpdateFixture fixture;
    std::filesystem::remove(fixture.root / "updates" / "pending" / kUpdateHoldFile);
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<bool>("update/auto_check", false);
    UpdateService service(config, [] {}, {}, ContainerEnvironment{});
    std::string error;
    ASSERT_TRUE(service.updateSettings({{"autoAction", "install"}, {"scheduledInstall", true}}, error));
    ASSERT_TRUE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
    ASSERT_TRUE(service.status()["scheduledInstallAt"].get<std::int64_t>() > 0);
}

#if defined(_WIN32)
namespace {
// What an antivirus scan does: opens the file without locking anyone out.
HANDLE openShared(const std::filesystem::path& file) {
    return CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                       nullptr, OPEN_EXISTING, 0, nullptr);
}
}  // namespace

TEST(UpdateStage, RenamingADirectoryWaitsUntilItsFilesAreReleased) {
    DownloadFixture fixture;
    const auto from = fixture.root / "from", to = fixture.root / "to";
    writeResponse(from / "app" / "core.exe", "x");
    HANDLE file = openShared(from / "app" / "core.exe");
    ASSERT_TRUE(file != INVALID_HANDLE_VALUE);
    std::error_code ec;
    std::filesystem::rename(from, to, ec);
    ASSERT_EQ(ec.value(), static_cast<int>(ERROR_ACCESS_DENIED)); // the failure this works around

    // Gives up in the end, and at once when cancelled.
    ASSERT_TRUE(static_cast<bool>(renameUpdateDirectory(from, to, {}, std::chrono::milliseconds(250))));
    auto started = std::chrono::steady_clock::now();
    ASSERT_TRUE(static_cast<bool>(renameUpdateDirectory(from, to, [] { return true; })));
    ASSERT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
    ASSERT_TRUE(std::filesystem::exists(from / "app" / "core.exe"));

    std::thread release([file] {
        std::this_thread::sleep_for(std::chrono::milliseconds(400));
        CloseHandle(file);
    });
    ec = renameUpdateDirectory(from, to);
    release.join();
    ASSERT_FALSE(static_cast<bool>(ec));
    ASSERT_TRUE(std::filesystem::exists(to / "app" / "core.exe"));
    ASSERT_FALSE(std::filesystem::exists(from));
}
#endif

TEST(UpdateStage, RenamingADirectoryDoesNotWaitForOtherErrors) {
    DownloadFixture fixture;
    std::filesystem::create_directories(fixture.root / "from");
    ASSERT_FALSE(static_cast<bool>(renameUpdateDirectory(fixture.root / "from", fixture.root / "to")));
    const auto started = std::chrono::steady_clock::now();
    ASSERT_TRUE(static_cast<bool>(renameUpdateDirectory(fixture.root / "missing", fixture.root / "other")));
    ASSERT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(1));
}

TEST(UpdateSchedule, VerifiedManagedDownloadHonorsScheduledImmediateAndDownloadOnlyModes) {
    for (const auto* mode : {"scheduled", "immediate", "download"}) {
        ScheduledUpdateFixture fixture;
        const auto pending = fixture.root / "updates" / "pending";
        std::filesystem::remove(pending / kUpdateHoldFile);
        std::filesystem::remove(pending / "update.json");
        std::filesystem::remove(pending);
        const auto package = fixture.root / "package";
        for (const auto* file : {
#if defined(_WIN32)
                                 "dice-next.exe", "app/dice-next-core.exe", "app/msvcp140.dll",
                                 "app/vcruntime140.dll", "app/vcruntime140_1.dll", "i18n/zh-Hans.json",
#else
                                 "dice-next", "dice-next-server", "start.sh", "i18n/zh-Hans.json",
#endif
                                 "web/dist/index.html", "docs/roadmap.md", "install-on-restart"}) {
            writeResponse(package / file, "test package, never executed");
#ifndef _WIN32
            std::filesystem::permissions(package / file, std::filesystem::perms::owner_all);
#endif
        }
#if defined(_WIN32)
        const auto archive = fixture.root / "fixture.zip";
        const auto packed = dice::proc::run(dice::proc::systemTool("tar.exe"),
            {"-a", "-cf", archive.string(), "package"}, 4096, true, fixture.root);
#else
        const auto archive = fixture.root / "fixture.tar.gz";
        const auto packed = dice::proc::run("/usr/bin/tar", {"-czf", archive.string(), "package"}, 4096, true, fixture.root);
#endif
        ASSERT_TRUE(packed.ok());
        std::ifstream input(archive, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        unsigned char digest[EVP_MAX_MD_SIZE]{};
        unsigned int length = 0;
        ASSERT_EQ(EVP_Digest(bytes.data(), bytes.size(), digest, &length, EVP_sha256(), nullptr), 1);
        std::ostringstream hex;
        for (unsigned int i = 0; i < length; ++i) hex << std::hex << std::setw(2) << std::setfill('0') << unsigned(digest[i]);
        auto manifest = nlohmann::json::parse(downloadManifest());
        manifest["assets"][0]["size"] = bytes.size();
        manifest["assets"][0]["sha256"] = hex.str();
        dice::ConfigManager config((fixture.root / "config").string());
        fixture.configure(config);
        const bool scheduled = std::string(mode) == "scheduled";
        const bool immediate = std::string(mode) == "immediate";
        config.set<bool>("update/scheduled_install", scheduled);
        if (!scheduled && !immediate) config.set<std::string>("update/auto_action", "download");
        std::atomic<int> restarts{0};
        auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                         int, std::string&, const UpdateService::CancellationCheck&) {
            writeResponse(output, url.find("update-manifest.json") != std::string::npos ? manifest.dump() : bytes);
            return true;
        };
        UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{}, fetch, {}, [] { return 86400 + 19 * 3600; });
        std::string error;
#if defined(_WIN32)
        // Another program opens a file as soon as it is extracted and keeps it for a while.
        std::atomic<bool> opened{false};
        std::thread scanner([&] {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
            while (!opened.load() && std::chrono::steady_clock::now() < deadline) {
                std::this_thread::yield();
                try {
                    for (const auto& entry : std::filesystem::directory_iterator(fixture.root / "updates")) {
                        if (entry.path().filename().string().rfind("extract-", 0) != 0) continue;
                        HANDLE file = openShared(entry.path() / "package" / "app" / "dice-next-core.exe");
                        if (file == INVALID_HANDLE_VALUE) continue;
                        opened.store(true);
                        std::this_thread::sleep_for(std::chrono::milliseconds(700));
                        CloseHandle(file);
                        break;
                    }
                } catch (const std::filesystem::filesystem_error&) {} // not there yet
            }
        });
        struct Join { std::thread& thread; ~Join() { thread.join(); } } joinScanner{scanner};
#endif
        ASSERT_TRUE(service.requestCheck(true, error));
        ASSERT_TRUE(waitUntil([&] {
            const auto phase = service.status()["phase"].get<std::string>();
            return phase == "scheduled" || phase == "staged" || phase == "error" || restarts.load() > 0;
        }, std::chrono::seconds(5)));
#if defined(_WIN32)
        ASSERT_TRUE(opened.load());
#endif
        ASSERT_TRUE(service.status()["error"].get<std::string>().empty());
        ASSERT_TRUE(service.status()["pending"].get<bool>());
        ASSERT_EQ(restarts.load(), immediate ? 1 : 0);
        ASSERT_EQ(pendingUpdateHeld(pending), !immediate);
        ASSERT_EQ(pendingUpdateMayApply(pending), scheduled || immediate);
        ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), scheduled ? 86400 + 20 * 3600 : 0);
        if (!immediate) ASSERT_EQ(service.status()["phase"].get<std::string>(), scheduled ? "scheduled" : "staged");
    }
}

TEST(UpdateSchedule, OverduePlanSurvivesRestartWithoutMovingToTomorrow) {
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    std::atomic<std::int64_t> clock{86400 + 19 * 3600};
    std::atomic<int> restarts{0};
    std::int64_t due = 0;
    {
        UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{}, {}, {}, [&] { return clock.load(); });
        due = service.status()["scheduledInstallAt"].get<std::int64_t>();
    }
    clock = due + 120;
    UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{}, {}, {}, [&] { return clock.load(); });
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), due);
    service.tick();
    ASSERT_TRUE(waitUntil([&] { return restarts.load() == 1; }));
}

TEST(UpdateSchedule, FailedRestartKeepsPackageHeldAndDoesNotRepeatAutomatically) {
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    std::atomic<std::int64_t> clock{86400 + 19 * 3600};
    std::atomic<int> restarts{0};
    UpdateService service(config, [&] { ++restarts; throw std::runtime_error("test restart failure"); }, {},
                          ContainerEnvironment{}, {}, {}, [&] { return clock.load(); });
    clock = service.status()["scheduledInstallAt"].get<std::int64_t>();
    service.tick();
    ASSERT_TRUE(waitUntil([&] { return service.status()["phase"].get<std::string>() == "error"; }));
    ASSERT_EQ(restarts.load(), 1);
    ASSERT_TRUE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
    service.tick();
    ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), 0);
    ASSERT_EQ(restarts.load(), 1);
}

TEST(UpdateSchedule, ExplicitRestartInstallsEarlyOnlyWhenAutomaticInstallationIsEnabled) {
    for (const auto* action : {"install", "download", "notify"}) {
        ScheduledUpdateFixture fixture;
        dice::ConfigManager config((fixture.root / "config").string());
        fixture.configure(config);
        config.set<std::string>("update/auto_action", action);
        std::atomic<int> restarts{0};
        UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{}, {}, {}, [] { return 86400 + 19 * 3600; });
        const bool install = std::string(action) == "install";
        if (install) ASSERT_TRUE(service.status()["scheduledInstallAt"].get<std::int64_t>() > 86400 + 19 * 3600);
        std::string error;
        ASSERT_TRUE(service.requestManualRestart(error));
        ASSERT_TRUE(waitUntil([&] { return restarts.load() == 1; }));
        ASSERT_EQ(pendingUpdateHeld(fixture.root / "updates" / "pending"), !install);
        ASSERT_EQ(restarts.load(), 1);
        if (install) ASSERT_EQ(service.status()["scheduledInstallAt"].get<std::int64_t>(), 0);
    }
}

TEST(UpdateSchedule, ExplicitRestartInsideContainerIsStillAnOrdinaryRestart) {
    TestWatchdog watchdog;
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    std::atomic<int> restarts{0};
    UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{true, "docker", "test"});
    std::string error;
    ASSERT_TRUE(service.requestManualRestart(error));
    ASSERT_EQ(restarts.load(), 1);
    ASSERT_TRUE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
}

TEST(UpdateSchedule, ExplicitRestartWithoutAReadyPackageIsStillAnOrdinaryRestart) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/auto_action", "install");
    std::atomic<int> restarts{0};
    UpdateService service(config, [&] { ++restarts; }, {}, ContainerEnvironment{});
    std::string error;
    ASSERT_TRUE(service.requestManualRestart(error));
    ASSERT_EQ(restarts.load(), 1);
    ASSERT_FALSE(service.status()["pending"].get<bool>());
}

TEST(UpdateService, CurrentVersionReportsItsActualReleaseChannel) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    UpdateService service(config, [] {}, {}, ContainerEnvironment{});
    const auto status = service.status();
    ASSERT_EQ(status["current"]["prerelease"].get<bool>(), dice::isPrerelease());
    ASSERT_EQ(status["current"]["tag"].get<std::string>(), "v" + dice::versionString() +
        (dice::isPrerelease() ? "-beta." + std::to_string(dice::buildNumber()) : ""));
    ASSERT_TRUE(status["cancelSupported"].get<bool>());
    ASSERT_FALSE(status["canCancel"].get<bool>());
    std::string error;
    ASSERT_FALSE(service.requestCancelDownload(error));
}

TEST(UpdateService, CancelDownloadStopsTransferAndAllowsRetryWithoutRestart) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "updates" / "downloads" / "previous-verified.zip", "abc");
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    std::atomic<int> attempts{0};
    std::atomic<bool> cancelled{false};
    std::atomic<bool> releaseTransfer{false};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck& shouldCancel) {
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, downloadManifest());
            return true;
        }
        const int attempt = ++attempts;
        writeResponse(output, "a");
        if (attempt > 1) return false;
        while (!shouldCancel()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        cancelled.store(true);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!releaseTransfer.load() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch);
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["downloadedBytes"].get<int>() == 1; }));
    ASSERT_FALSE(service.requestDownload(error));
    ASSERT_EQ(service.status()["downloadedBytes"].get<int>(), 1);
    ASSERT_TRUE(service.requestCancelDownload(error));
    ASSERT_TRUE(waitUntil([&] { return cancelled.load(); }));
    EXPECT_EQ(service.status()["phase"].get<std::string>(), std::string("cancelling"));
    EXPECT_FALSE(service.requestCheck(true, error));
    EXPECT_FALSE(service.requestDownload(error));
    releaseTransfer.store(true);
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
    ASSERT_EQ(service.status()["phase"].get<std::string>(), std::string("cancelled"));
    ASSERT_EQ(service.status()["error"].get<std::string>(), std::string());
    ASSERT_FALSE(service.status()["canCancel"].get<bool>());
    ASSERT_EQ(std::distance(std::filesystem::directory_iterator(fixture.root / "updates" / "downloads"),
        std::filesystem::directory_iterator()), 1);
    ASSERT_TRUE(std::filesystem::is_regular_file(fixture.root / "updates" / "downloads" / "previous-verified.zip"));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
    ASSERT_EQ(attempts.load(), 2);
}

TEST(UpdateService, StalledSourceIsCancelledBeforeTryingTheNextMirror) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json", R"({"mirrors":["https://backup.example"]})");
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "auto");
    std::atomic<bool> stalledCancelled{false};
    std::atomic<bool> fallbackStarted{false};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck& shouldCancel) {
        const bool mirror = url.rfind("https://backup.example", 0) == 0;
        if (url.find("update-manifest.json") != std::string::npos) {
            if (mirror) return false; // Include failed probe sources as download fallbacks.
            writeResponse(output, downloadManifest());
            return true;
        }
        if (!mirror) {
            writeResponse(output, "a");
            while (!shouldCancel()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            stalledCancelled.store(true);
            return false;
        }
        fallbackStarted.store(stalledCancelled.load());
        writeResponse(output, "bad"); // A reachable mirror must still pass the checksum.
        return true;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
    ASSERT_TRUE(stalledCancelled.load());
    ASSERT_TRUE(fallbackStarted.load());
    const auto status = service.status();
    ASSERT_EQ(status["phase"].get<std::string>(), std::string("error"));
    ASSERT_TRUE(status["error"].get<std::string>().find("download stalled") != std::string::npos);
    ASSERT_TRUE(status["error"].get<std::string>().find("SHA-256 mismatch") != std::string::npos);
    ASSERT_TRUE(std::filesystem::is_empty(fixture.root / "updates" / "downloads"));
    ASSERT_TRUE(service.requestCheck(true, error));
}

TEST(UpdateService, DownloadUsesChangedSourceAndRecoversAfterAllSourcesTimeout) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    std::atomic<int> customAttempts{0};
    std::atomic<int> directAttempts{0};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck& shouldCancel) {
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, downloadManifest());
            return true;
        }
        if (url.rfind("https://custom.example", 0) == 0) ++customAttempts;
        else ++directAttempts;
        while (!shouldCancel()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    ASSERT_TRUE(service.updateSettings({{"source", "custom"}, {"customMirror", "https://custom.example"}}, error));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
    ASSERT_EQ(service.status()["phase"].get<std::string>(), std::string("error"));
    ASSERT_EQ(customAttempts.load(), 1);
    ASSERT_EQ(directAttempts.load(), 0);
    ASSERT_TRUE(service.updateSettings({{"source", "direct"}}, error));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
    ASSERT_EQ(directAttempts.load(), 1);
}

TEST(UpdateService, ContinuingProgressDoesNotTriggerIdleTimeout) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    std::atomic<bool> unexpectedlyCancelled{false};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck& shouldCancel) {
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, downloadManifest());
            return true;
        }
        std::filesystem::create_directories(output.parent_path());
        std::ofstream transfer(output, std::ios::binary);
        for (int i = 0; i < 12; ++i) {
            transfer.put('a');
            transfer.flush(); // Model a real download: monotonically append, never truncate.
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            if (shouldCancel()) { unexpectedlyCancelled.store(true); return false; }
        }
        return true;
    };
    auto policy = quickDownloadPolicy();
    policy.idleTimeout = std::chrono::milliseconds(500);
    policy.attemptTimeout = std::chrono::seconds(5);
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, policy);
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    const auto started = std::chrono::steady_clock::now();
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }, std::chrono::seconds(5)));
    ASSERT_TRUE(std::chrono::steady_clock::now() - started > policy.idleTimeout);
    ASSERT_FALSE(unexpectedlyCancelled.load());
    ASSERT_TRUE(service.status()["error"].get<std::string>().find("SHA-256 mismatch") != std::string::npos);
}

TEST(UpdateService, AttemptDeadlineStopsEvenAContinuouslyProgressingTransfer) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    auto policy = quickDownloadPolicy();
    policy.idleTimeout = std::chrono::seconds(1);
    policy.attemptTimeout = std::chrono::milliseconds(100);
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck& shouldCancel) {
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, downloadManifest());
            return true;
        }
        int bytes = 0;
        while (!shouldCancel()) {
            writeResponse(output, std::string(++bytes, 'a'));
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, policy);
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
    ASSERT_TRUE(service.status()["error"].get<std::string>().find("attempt timed out") != std::string::npos);
    ASSERT_TRUE(std::filesystem::is_empty(fixture.root / "updates" / "downloads"));
}

namespace {
std::string largeDownloadManifest() {
    auto manifest = nlohmann::json::parse(downloadManifest());
    manifest["assets"][0]["size"] = 1000000;
    return manifest.dump();
}

// Appends one byte every 10 ms until cancelled: always "progressing", never fast.
bool trickle(const std::filesystem::path& output, const UpdateService::CancellationCheck& shouldCancel) {
    std::filesystem::create_directories(output.parent_path());
    std::ofstream transfer(output, std::ios::binary);
    while (!shouldCancel()) {
        transfer.put('a');
        transfer.flush();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

DownloadPolicy slowDetectingPolicy() {
    auto policy = quickDownloadPolicy();
    policy.idleTimeout = std::chrono::seconds(2);
    policy.attemptTimeout = std::chrono::seconds(10);
    policy.slowWindow = std::chrono::milliseconds(200);
    policy.slowEta = std::chrono::seconds(1);
    return policy;
}
} // namespace

TEST(UpdateService, TricklingSourceIsAbandonedWhileAnotherSourceIsLeft) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json", R"({"mirrors":["https://backup.example"]})");
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "auto");
    std::atomic<bool> fallbackStarted{false};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck& shouldCancel) {
        const bool mirror = url.rfind("https://backup.example", 0) == 0;
        if (url.find("update-manifest.json") != std::string::npos) {
            if (mirror) return false;
            writeResponse(output, largeDownloadManifest());
            return true;
        }
        if (!mirror) return trickle(output, shouldCancel);
        fallbackStarted.store(true);
        writeResponse(output, "bad");
        return true;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, slowDetectingPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    const auto started = std::chrono::steady_clock::now();
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }, std::chrono::seconds(5)));
    ASSERT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(2));
    ASSERT_TRUE(fallbackStarted.load());
    const auto message = service.status()["error"].get<std::string>();
    ASSERT_TRUE(message.find("download too slow") != std::string::npos);
    ASSERT_TRUE(message.find("SHA-256 mismatch") != std::string::npos);
}

TEST(UpdateService, LastSourceIsNotAbandonedForBeingSlow) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck& shouldCancel) {
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, largeDownloadManifest());
            return true;
        }
        return trickle(output, shouldCancel);
    };
    auto policy = slowDetectingPolicy();
    policy.attemptTimeout = std::chrono::milliseconds(800);
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, policy);
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }, std::chrono::seconds(5)));
    const auto message = service.status()["error"].get<std::string>();
    ASSERT_TRUE(message.find("attempt timed out") != std::string::npos);
    ASSERT_TRUE(message.find("too slow") == std::string::npos);
}

TEST(UpdateService, TransferExceptionRemovesPartialAndAllowsRetry) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck&) -> bool {
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, downloadManifest());
            return true;
        }
        writeResponse(output, "a");
        throw std::runtime_error("simulated transport exception");
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    for (int attempt = 0; attempt < 2; ++attempt) {
        ASSERT_TRUE(service.requestDownload(error));
        ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
        ASSERT_TRUE(service.status()["error"].get<std::string>().find("transport exception") != std::string::npos);
        ASSERT_TRUE(std::filesystem::is_empty(fixture.root / "updates" / "downloads"));
    }
}

TEST(UpdateService, ChangedSettingsDuringCheckCannotRestoreAnExcludedSource) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    std::atomic<bool> probeStarted{false}, releaseProbe{false}, usedCustom{false};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck& shouldCancel) {
        if (url.find("update-manifest.json") != std::string::npos) {
            probeStarted.store(true);
            while (!releaseProbe.load() && !shouldCancel()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            writeResponse(output, downloadManifest());
            return true;
        }
        usedCustom.store(url.rfind("https://custom.example", 0) == 0);
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return probeStarted.load(); }));
    ASSERT_TRUE(service.updateSettings({{"source", "custom"}, {"customMirror", "https://custom.example"}}, error));
    releaseProbe.store(true);
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
    ASSERT_TRUE(usedCustom.load());
}

#if !defined(_WIN32)
TEST(UpdateService, VerifiedDownloadAndCacheReuseStillWork) {
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    std::atomic<int> transfers{0};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck&) {
        if (url.find("update-manifest.json") != std::string::npos) writeResponse(output, downloadManifest());
        else { ++transfers; writeResponse(output, "abc"); }
        return true;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    for (int attempt = 0; attempt < 2; ++attempt) {
        ASSERT_TRUE(service.requestDownload(error));
        ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
        ASSERT_EQ(service.status()["phase"].get<std::string>(), std::string("downloaded"));
        ASSERT_FALSE(service.status()["canCancel"].get<bool>());
    }
    ASSERT_EQ(transfers.load(), 1);
    ASSERT_EQ(service.status()["source"].get<std::string>(), std::string("local cache"));
    ASSERT_TRUE(std::filesystem::is_regular_file(fixture.root / "updates" / "downloads" / "test-update.zip"));
}
#endif

TEST(UpdateManifest, OptionalNotesRemainBackwardCompatibleAndHaveBoundedReadablePreview) {
    auto root=nlohmann::json::parse(validManifest());ReleaseManifest manifest;std::string error;
    ASSERT_TRUE(parseReleaseManifest(root.dump(),manifest,error));ASSERT_TRUE(manifest.releaseNotes.empty());
    root["release_notes"]="## 问题修复\n- 修复通知内容 ([主程序](https://example.com/commit))\n## 源码与完整比较\n<details>internal history</details>";
    ASSERT_TRUE(parseReleaseManifest(root.dump(),manifest,error));
    const auto notes=releaseNotesPreview(manifest.releaseNotes);
    ASSERT_TRUE(notes.find("修复通知内容")!=std::string::npos);ASSERT_TRUE(notes.find("internal history")==std::string::npos);
    ASSERT_TRUE(notes.find("https://example.com")==std::string::npos);
    root["release_notes"]=42;ASSERT_TRUE(parseReleaseManifest(root.dump(),manifest,error));ASSERT_TRUE(manifest.releaseNotes.empty());
    root["release_notes"]=std::string(25000,'a');ASSERT_TRUE(parseReleaseManifest(root.dump(),manifest,error));
    ASSERT_TRUE(manifest.releaseNotes.size()<=24000);ASSERT_TRUE(releaseNotesPreview(manifest.releaseNotes).size()<3400);
    ASSERT_TRUE(releaseNotesPreview("").find("不代表没有改动")!=std::string::npos);
    const auto utf8=boundedReleaseNotes("测试测试",5);ASSERT_TRUE(nlohmann::json::parse(nlohmann::json(utf8).dump()).is_string());
    ASSERT_TRUE(releaseNotesPreview("## 性能\n耗时 <500ms，保留后续文字").find("<500ms，保留后续文字")!=std::string::npos);
}
TEST(UpdateService, FailedCheckReportsTheActualSourceFailureAndKeepsCurrentProgram) {
    DownloadFixture fixture;dice::ConfigManager config((fixture.root/"config").string());
    config.set<bool>("update/auto_check",false);config.set<std::string>("update/source","direct");
    std::mutex mutex;std::string event,text;
    auto fetch=[](const std::string&,const std::filesystem::path&,std::uint64_t,int,std::string& error,const UpdateService::CancellationCheck&) {
        error="模拟上游 HTTP 503";return false;
    };
    UpdateService service(config,[]{},[&](const auto& e,const auto& message){std::lock_guard lock(mutex);event=e;text=message;},ContainerEnvironment{},fetch);
    std::string error;ASSERT_TRUE(service.requestCheck(true,error));
    ASSERT_TRUE(waitUntil([&]{std::lock_guard lock(mutex);return !text.empty();}));
    {std::lock_guard lock(mutex);ASSERT_EQ(event,std::string("update_error"));
     ASSERT_TRUE(text.find("模拟上游 HTTP 503")!=std::string::npos);ASSERT_TRUE(text.find("未下载或替换")!=std::string::npos);}
}
TEST(UpdateService, NewVersionNotificationIncludesRealChangesWithoutAnotherNetworkRequest) {
    DownloadFixture fixture;dice::ConfigManager config((fixture.root/"config").string());
    config.set<bool>("update/auto_check",false);config.set<std::string>("update/source","direct");config.set<std::string>("update/auto_action","notify");
    auto manifest=nlohmann::json::parse(downloadManifest());manifest["release_notes"]="## 问题修复\n- 修复通知缺少插件名称\n- 保留群组昵称";
    std::atomic<int> requests{0};std::mutex mutex;std::string event,text;
    auto fetch=[&](const std::string&,const std::filesystem::path& output,std::uint64_t,int,std::string&,const UpdateService::CancellationCheck&) {
        ++requests;writeResponse(output,manifest.dump());return true;
    };
    UpdateService service(config,[]{},[&](const auto& e,const auto& message){std::lock_guard lock(mutex);event=e;text=message;},ContainerEnvironment{},fetch);
    std::string error;ASSERT_TRUE(service.requestCheck(true,error));
    ASSERT_TRUE(waitUntil([&]{std::lock_guard lock(mutex);return !text.empty();}));
    {std::lock_guard lock(mutex);ASSERT_EQ(event,std::string("update_available"));
     for(const auto* expected:{"修复通知缺少插件名称","保留群组昵称","v99.0.0-beta.900","当前版本","更新策略","发布页"})ASSERT_TRUE(text.find(expected)!=std::string::npos);}
    ASSERT_EQ(requests.load(),1);
}

TEST(UpdateManifest, ParsesAndSelectsExactPlatformAsset) {
    ReleaseManifest manifest;
    std::string error;
    ASSERT_TRUE(parseReleaseManifest(validManifest(), manifest, error));
    ASSERT_EQ(manifest.tag, std::string("v3.0.0-beta.900"));
    ASSERT_EQ(manifest.build, 900);

    const ReleaseAsset* windows = selectAsset(manifest, "windows", "amd64");
    ASSERT_TRUE(windows != nullptr);
    ASSERT_EQ(windows->size, static_cast<std::uint64_t>(123456));
    ASSERT_TRUE(selectAsset(manifest, "windows", "arm64") == nullptr);
}

TEST(UpdateManifest, AcceptsAndroidApkAndIgnoresUnknownOs) {
    auto root = nlohmann::json::parse(validManifest());
    root["android_assets"].push_back({
        {"os", "android"}, {"arch", "arm64"},
        {"name", "DiceNext-android.apk"},
        {"sha256", "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"},
        {"size", 30000000}
    });
    root["assets"].push_back({
        {"os", "freebsd"}, {"arch", "amd64"},
        {"name", "DiceNext-freebsd-amd64.tar.gz"},
        {"sha256", "aa3456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0"},
        {"size", 111}
    });
    ReleaseManifest manifest;
    std::string error;
    ASSERT_TRUE(parseReleaseManifest(root.dump(), manifest, error));
    ASSERT_TRUE(selectAsset(manifest, "android", "arm64") != nullptr);
    ASSERT_TRUE(selectAsset(manifest, "freebsd", "amd64") == nullptr);
}

TEST(UpdateManifest, SelectsAndroidPackageForTheRunningVariant) {
    auto root = nlohmann::json::parse(validManifest());
    nlohmann::json apk = {
        {"os", "android"}, {"arch", "arm64"},
        {"name", "DiceNext-android.apk"},
        {"sha256", "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"},
        {"size", 30000000}
    };
    root["android_assets"].push_back(apk);
    ReleaseManifest manifest;
    std::string error;
    ASSERT_TRUE(parseReleaseManifest(root.dump(), manifest, error, true));
    EXPECT_EQ(selectAsset(manifest, "android", "arm64"), nullptr);

    apk["name"] = "DiceNext-App-android-arm64.apk";
    root["android_flutter_assets"].push_back(apk);
    ASSERT_TRUE(parseReleaseManifest(root.dump(), manifest, error, true));
    auto* flutter = selectAsset(manifest, "android", "arm64");
    ASSERT_TRUE(flutter);
    EXPECT_EQ(flutter->name, "DiceNext-App-android-arm64.apk");
    ASSERT_TRUE(parseReleaseManifest(root.dump(), manifest, error));
    auto* webview = selectAsset(manifest, "android", "arm64");
    ASSERT_TRUE(webview);
    EXPECT_EQ(webview->name, "DiceNext-android.apk");
}

TEST(UpdateManifest, PrefersTheAbiListOverTheArm64OnlyAndroidKeys) {
    auto root = nlohmann::json::parse(validManifest());
    auto apk = [](const char* arch, const char* name) {
        return nlohmann::json{{"os", "android"}, {"arch", arch}, {"name", name},
            {"sha256", "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"},
            {"size", 30000000}};
    };
    root["android_flutter_assets"].push_back(apk("arm64", "old-arm64.apk"));
    root["android_flutter_abi_assets"].push_back(apk("arm64", "App-arm64.apk"));
    root["android_flutter_abi_assets"].push_back(apk("amd64", "App-x86_64.apk"));
    ReleaseManifest manifest;
    std::string error;
    ASSERT_TRUE(parseReleaseManifest(root.dump(), manifest, error, true));
    auto* x64 = selectAsset(manifest, "android", "amd64");
    ASSERT_TRUE(x64);
    EXPECT_EQ(x64->name, "App-x86_64.apk");
    EXPECT_EQ(selectAsset(manifest, "android", "arm64")->name, "App-arm64.apk");

    // The arm64-only key still may hold one entry; that is all older cores accept.
    root["android_assets"].push_back(apk("arm64", "a.apk"));
    root["android_assets"].push_back(apk("amd64", "b.apk"));
    EXPECT_FALSE(parseReleaseManifest(root.dump(), manifest, error));
}

TEST(UpdateManifest, PrefersTheV3ListAndSkipsUnknownArchitectures) {
    auto root = nlohmann::json::parse(validManifest());
    auto apk = [](const char* arch, const char* name) {
        return nlohmann::json{{"os", "android"}, {"arch", arch}, {"name", name},
            {"sha256", "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"},
            {"size", 30000000}};
    };
    root["android_flutter_assets"].push_back(apk("arm64", "old-arm64.apk"));
    root["android_flutter_abi_assets"].push_back(apk("arm64", "abi-arm64.apk"));
    root["android_flutter_abi_assets"].push_back(apk("amd64", "abi-x86_64.apk"));
    root["android_flutter_assets_v3"].push_back(apk("arm64", "App-arm64.apk"));
    root["android_flutter_assets_v3"].push_back(apk("amd64", "App-x86_64.apk"));
    root["android_flutter_assets_v3"].push_back(apk("armv7", "App-armv7.apk"));
    root["android_flutter_assets_v3"].push_back(apk("riscv64", "App-riscv64.apk"));
    ReleaseManifest manifest;
    std::string error;
    ASSERT_TRUE(parseReleaseManifest(root.dump(), manifest, error, true));
    auto* armv7 = selectAsset(manifest, "android", "armv7");
    ASSERT_TRUE(armv7);
    EXPECT_EQ(armv7->name, "App-armv7.apk");
    EXPECT_EQ(selectAsset(manifest, "android", "arm64")->name, "App-arm64.apk");
    EXPECT_EQ(selectAsset(manifest, "android", "riscv64"), nullptr);

    // A desktop package for an architecture this core does not know is skipped too.
    root["assets"].push_back({{"os", "linux"}, {"arch", "riscv64"}, {"name", "linux-riscv64.tar.gz"},
        {"sha256", "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"},
        {"size", 30000000}});
    EXPECT_TRUE(parseReleaseManifest(root.dump(), manifest, error));
}

TEST(UpdateApk, StagesApkWithoutExtractingAnArchive) {
    ASSERT_TRUE(looksLikeAndroidApk("DiceNext-android.apk"));
    ASSERT_TRUE(looksLikeAndroidApk(std::filesystem::path("updates") / "DiceNext-android.APK"));
    ASSERT_FALSE(looksLikeAndroidApk("dice-next-linux-arm64.tar.gz"));

    DownloadFixture fixture;
    const auto apk = fixture.root / "DiceNext-android.apk";
    writeResponse(apk, "apk-bytes");
    ReleaseManifest manifest;
    std::string parseError;
    ASSERT_TRUE(parseReleaseManifest(validManifest(), manifest, parseError));
    std::string error;
    ASSERT_TRUE(prepareApkUpdateStage(apk, manifest, error));
    const auto staged = fixture.root / "updates" / "pending" / "DiceNext-android.apk";
    ASSERT_TRUE(std::filesystem::is_regular_file(staged));
    ASSERT_TRUE(std::filesystem::is_regular_file(fixture.root / "updates" / "pending" / "update.json"));
}

TEST(UpdateManifest, RejectsWrongRepositoryAndDigest) {
    ReleaseManifest manifest;
    std::string error;
    std::string wrongRepository = validManifest();
    const std::string official = "DiceZone/Dice-Next";
    wrongRepository.replace(wrongRepository.find(official), official.size(), "someone/fork");
    ASSERT_FALSE(parseReleaseManifest(wrongRepository, manifest, error));

    std::string wrongDigest = validManifest();
    const std::string digest =
        "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";
    wrongDigest.replace(wrongDigest.find(digest), digest.size(), "not-a-sha256");
    ASSERT_FALSE(parseReleaseManifest(wrongDigest, manifest, error));

    std::string wrongTag = validManifest();
    const std::string tag = "v3.0.0-beta.900";
    wrongTag.replace(wrongTag.find(tag), tag.size(), "v3.0.0-beta.901");
    ASSERT_FALSE(parseReleaseManifest(wrongTag, manifest, error));

    auto duplicateAsset = nlohmann::json::parse(validManifest());
    duplicateAsset["assets"].push_back(duplicateAsset["assets"][0]);
    ASSERT_FALSE(parseReleaseManifest(duplicateAsset.dump(), manifest, error));
}

TEST(UpdateVersion, ComparesSemanticVersionBeforeBuild) {
    ASSERT_TRUE(compareRelease("3.0.0", 899, "3.0.0", 900) < 0);
    ASSERT_TRUE(compareRelease("3.0.1", 1, "3.0.0", 9999) > 0);
    ASSERT_EQ(compareRelease("3.1.0", 5, "3.1.0", 5), 0);
}

TEST(UpdateArchive, RejectsAbsoluteAndTraversalEntries) {
    ASSERT_TRUE(archiveEntrySafe("DiceNext-beta/app/dice-next-core.exe"));
    ASSERT_TRUE(archiveEntrySafe("DiceNext-beta/web/dist/index.html"));
    ASSERT_FALSE(archiveEntrySafe("../outside.exe"));
    ASSERT_FALSE(archiveEntrySafe("DiceNext-beta/../../outside.exe"));
    ASSERT_FALSE(archiveEntrySafe("C:/Windows/System32/file.dll"));
    ASSERT_FALSE(archiveEntrySafe("/absolute/path"));
    ASSERT_FALSE(archiveEntrySafe("DiceNext-beta\\..\\outside.exe"));
}

TEST(UpdateArchive, AcceptsCurrentAppRuntimeAndLegacyLibLayouts) {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() /
        ("dice_next_update_package_" + std::to_string(nonce));
    const auto touch = [&](const fs::path& relative) {
        fs::create_directories((root / relative).parent_path());
        std::ofstream(root / relative, std::ios::binary) << 'x';
    };

    touch("dice-next.exe");
    touch(fs::path("app") / "dice-next-core.exe");
    touch(fs::path("web") / "dist" / "index.html");
    touch(fs::path("docs") / "roadmap.md");
    fs::create_directories(root / "i18n");
    touch(fs::path("app") / "msvcp140.dll");
    touch(fs::path("app") / "vcruntime140.dll");
    touch(fs::path("app") / "vcruntime140_1.dll");
    ASSERT_TRUE(missingWindowsPackageComponents(root).empty());

    fs::remove(root / "app" / "msvcp140.dll");
    ASSERT_FALSE(missingWindowsPackageComponents(root).empty());
    fs::create_directories(root / "lib");
    ASSERT_TRUE(missingWindowsPackageComponents(root).empty());

    std::error_code ec;
    fs::remove_all(root, ec);
}

TEST(UpdateMirror, PrefixesFullGithubUrl) {
    const std::string original =
        "https://github.com/DiceZone/Dice-Next/releases/latest/download/update-manifest.json";
    ASSERT_EQ(buildMirroredUrl(original, ""), original);
    ASSERT_EQ(buildMirroredUrl(original, "https://ghproxy.example"),
        std::string("https://ghproxy.example/") + original);
    ASSERT_EQ(buildMirroredUrl(original, "https://ghproxy.example/"),
        std::string("https://ghproxy.example/") + original);
}

TEST(UpdateAssetName, RecoversGithubNormalizedLegacyParentheses) {
    const auto legacy = githubAssetNameCandidates(
        "DiceNext-beta-3.0.0(873)-windows-amd64.zip");
    ASSERT_EQ(legacy.size(), static_cast<std::size_t>(2));
    ASSERT_EQ(legacy[0], std::string("DiceNext-beta-3.0.0(873)-windows-amd64.zip"));
    ASSERT_EQ(legacy[1], std::string("DiceNext-beta-3.0.0.873.-windows-amd64.zip"));

    const auto safe = githubAssetNameCandidates(
        "DiceNext-beta-3.0.0-874-windows-amd64.zip");
    ASSERT_EQ(safe.size(), static_cast<std::size_t>(1));
    ASSERT_EQ(safe[0], std::string("DiceNext-beta-3.0.0-874-windows-amd64.zip"));
}

TEST(UpdateContainer, DetectsExplicitAndRuntimeFallbackSignals) {
    ContainerDetectionInput explicitMarker;
    explicitMarker.diceNextMarker = " docker ";
    auto detected = detectContainerEnvironment(explicitMarker);
    ASSERT_TRUE(detected.detected);
    ASSERT_EQ(detected.type, std::string("docker"));
    ASSERT_EQ(detected.evidence, std::string("DICENEXT_CONTAINER"));

    ContainerDetectionInput kubernetes;
    kubernetes.kubernetesServiceHost = "10.96.0.1";
    detected = detectContainerEnvironment(kubernetes);
    ASSERT_TRUE(detected.detected);
    ASSERT_EQ(detected.type, std::string("kubernetes"));

    ContainerDetectionInput podman;
    podman.containerEnvFile = true;
    detected = detectContainerEnvironment(podman);
    ASSERT_TRUE(detected.detected);
    ASSERT_EQ(detected.type, std::string("podman"));

    ContainerDetectionInput systemd;
    systemd.systemdMarker = "systemd-nspawn\n";
    detected = detectContainerEnvironment(systemd);
    ASSERT_TRUE(detected.detected);
    ASSERT_EQ(detected.type, std::string("container"));
    ASSERT_EQ(detected.evidence, std::string("/run/systemd/container"));

    ContainerDetectionInput dotnet;
    dotnet.dotnetMarker = "true";
    detected = detectContainerEnvironment(dotnet);
    ASSERT_TRUE(detected.detected);
    ASSERT_EQ(detected.type, std::string("container"));
    ASSERT_EQ(detected.evidence, std::string("DOTNET_RUNNING_IN_CONTAINER"));

    ContainerDetectionInput cgroup;
    cgroup.cgroup = "0::/system.slice/docker-0123456789abcdef.scope";
    detected = detectContainerEnvironment(cgroup);
    ASSERT_TRUE(detected.detected);
    ASSERT_EQ(detected.type, std::string("docker"));

    ContainerDetectionInput mountInfo;
    mountInfo.mountInfo =
        "36 25 0:32 / / rw,relatime - overlay overlay "
        "rw,lowerdir=/var/lib/docker/overlay2/l";
    detected = detectContainerEnvironment(mountInfo);
    ASSERT_TRUE(detected.detected);
    ASSERT_EQ(detected.type, std::string("docker"));
}

TEST(UpdateContainer, IgnoresFalseMarkersAndBlocksEveryMutationEntry) {
    ContainerDetectionInput host;
    host.diceNextMarker = "false";
    host.standardMarker = "off";
    host.cgroup = "0::/system.slice/docker-dice-next.service";
    host.mountInfo =
        "36 25 8:1 / / rw,relatime - ext4 /dev/sda1 rw\n"
        "100 36 0:45 / /var/lib/docker/containers/abc/mounts/shm rw - tmpfs shm rw";
    ASSERT_FALSE(detectContainerEnvironment(host).detected);

    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path configPath = fs::temp_directory_path() /
        ("dice_next_container_update_config_" + std::to_string(nonce));
    dice::ConfigManager config(configPath.string());
    config.set<std::string>("update/auto_action", "install");
    {
        UpdateService service(config, [] {}, {},
            ContainerEnvironment{true, "docker", "DICENEXT_CONTAINER"});
        const auto status = service.status();
        ASSERT_FALSE(status.value("downloadSupported", true));
        ASSERT_FALSE(status.value("installSupported", true));
        ASSERT_EQ(status.value("selfUpdateBlockedReason", std::string()),
            std::string("container"));
        ASSERT_TRUE(status.at("runtime").value("container", false));
        ASSERT_EQ(status.at("runtime").value("containerType", std::string()),
            std::string("docker"));
        ASSERT_EQ(status.at("settings").value("autoAction", std::string()),
            std::string("notify"));

        std::string error;
        ASSERT_FALSE(service.requestDownload(error));
        ASSERT_TRUE(error.find("disabled inside containers") != std::string::npos);
        error.clear();
        ASSERT_FALSE(service.requestInstall(error));
        ASSERT_TRUE(error.find("disabled inside containers") != std::string::npos);
        error.clear();
        ASSERT_FALSE(service.updateSettings(
            nlohmann::json{{"autoAction", "download"}}, error));
        ASSERT_TRUE(error.find("disabled inside containers") != std::string::npos);
        error.clear();
        ASSERT_FALSE(service.updateSettings(
            nlohmann::json{{"autoAction", "install"}}, error));
        ASSERT_TRUE(error.find("disabled inside containers") != std::string::npos);
    }
    std::error_code ec;
    fs::remove_all(configPath, ec);
}

TEST(UpdateService, RepeatedIdleShutdownDoesNotLoseWorkerWakeup) {
    TestWatchdog watchdog(std::chrono::seconds(15));
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<bool>("update/auto_check", false);
    config.set<std::string>("update/auto_action", "notify");
    std::atomic<int> restarts{0};
    constexpr int iterations = 2000;
    for (int i = 0; i < iterations; ++i) {
        auto service = std::make_unique<UpdateService>(
            config, [&] { ++restarts; }, UpdateService::NotifyCallback{}, ContainerEnvironment{});
        // Cover shutdown before worker admission, after a scheduler handoff,
        // and after the same ordinary-restart path that stalled Linux CI.
        if (i % 3 == 1) std::this_thread::yield();
        if (i % 3 == 2) {
            std::string error;
            ASSERT_TRUE(service->requestManualRestart(error));
        }
        service.reset();
    }
    ASSERT_EQ(restarts.load(), iterations / 3);
}

TEST(UpdateService, PortableWorkerStartsAndStopsCleanly) {
    TestWatchdog watchdog;
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path configPath = fs::temp_directory_path() /
        ("dice_next_update_config_" + std::to_string(nonce));
    dice::ConfigManager config(configPath.string());
    {
        UpdateService service(config, [] {});
        ASSERT_EQ(service.status().value("phase", std::string()), std::string("idle"));
    }
    std::error_code ec;
    fs::remove_all(configPath, ec);
}

TEST(UpdateService, StopCancelsAnActiveDownloadAndJoinsTransfer) {
    TestWatchdog watchdog;
    DownloadFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    config.set<std::string>("update/auto_action", "notify");
    std::atomic<bool> transferStarted{false};
    std::atomic<bool> observedCancellation{false};
    std::atomic<int> transfersFinished{0};
    std::atomic<int> restarts{0};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string& error, const UpdateService::CancellationCheck& cancelled) {
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, downloadManifest());
            return true;
        }
        writeResponse(output, "a");
        transferStarted.store(true, std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
        while (!cancelled() && std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        observedCancellation.store(cancelled(), std::memory_order_release);
        ++transfersFinished;
        error = "cancelled";
        return false;
    };
    auto service = std::make_unique<UpdateService>(
        config, [&] { ++restarts; }, UpdateService::NotifyCallback{}, ContainerEnvironment{}, fetch);
    std::string error;
    ASSERT_TRUE(service->requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service->status()["phase"] == "available"; }));
    ASSERT_TRUE(service->requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return transferStarted.load(std::memory_order_acquire); }));
    const auto stoppingAt = std::chrono::steady_clock::now();
    service.reset();
    ASSERT_TRUE(std::chrono::steady_clock::now() - stoppingAt < std::chrono::seconds(1));
    ASSERT_TRUE(observedCancellation.load(std::memory_order_acquire));
    ASSERT_EQ(transfersFinished.load(), 1);
    ASSERT_EQ(restarts.load(), 0);
    ASSERT_TRUE(std::filesystem::is_empty(fixture.root / "updates" / "downloads"));
}

TEST(UpdateService, StopCancelsQueuedInstallationWithoutRestarting) {
    TestWatchdog watchdog;
    ScheduledUpdateFixture fixture;
    dice::ConfigManager config((fixture.root / "config").string());
    fixture.configure(config);
    std::atomic<int> restarts{0};
    auto service = std::make_unique<UpdateService>(
        config, [&] { ++restarts; }, UpdateService::NotifyCallback{}, ContainerEnvironment{});
    std::string error;
    ASSERT_TRUE(service->requestInstall(error));
    service.reset();
    ASSERT_EQ(restarts.load(), 0);
    ASSERT_TRUE(pendingUpdateHeld(fixture.root / "updates" / "pending"));
}

TEST(UpdateSubprocess, CancellationTerminatesAndReapsChildPromptly) {
    std::atomic<bool> cancel{false};
    std::thread trigger([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(80));
        cancel.store(true, std::memory_order_release);
    });
    const auto started = std::chrono::steady_clock::now();
#if defined(_WIN32)
    const auto result = dice::proc::runCancellable(
        dice::proc::systemTool("ping.exe"), {"-n", "30", "127.0.0.1"},
        [&] { return cancel.load(std::memory_order_acquire); }, 1024);
#else
    const auto result = dice::proc::runCancellable(
        "sleep", {"30"}, [&] { return cancel.load(std::memory_order_acquire); }, 1024);
#endif
    trigger.join();
    const auto elapsed = std::chrono::steady_clock::now() - started;
    ASSERT_TRUE(result.cancelled);
    ASSERT_TRUE(elapsed < std::chrono::seconds(2));
}

TEST(UpdateService, StopCancelsAnActiveManifestFetch) {
    TestWatchdog watchdog;
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() /
        ("dice_next_update_cancel_" + std::to_string(nonce));
    fs::create_directories(root);
    {
        ScopedCurrentPath currentPath(root);
        dice::ConfigManager config((root / "config").string());
        config.set<std::string>("update/source", "direct");
        std::atomic<bool> started{false};
        std::atomic<bool> observedCancellation{false};
        auto fetch = [&](const std::string&, const fs::path&, std::uint64_t, int,
                         std::string& error,
                         const UpdateService::CancellationCheck& cancelled) {
            started.store(true, std::memory_order_release);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (std::chrono::steady_clock::now() < deadline) {
                if (cancelled()) {
                    observedCancellation.store(true, std::memory_order_release);
                    error = "cancelled";
                    return false;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            error = "test fetch timeout";
            return false;
        };

        auto service = std::make_unique<UpdateService>(
            config, [] {}, UpdateService::NotifyCallback{}, ContainerEnvironment{}, fetch);
        std::string error;
        ASSERT_TRUE(service->requestCheck(true, error));
        ASSERT_TRUE(waitUntil([&] { return started.load(std::memory_order_acquire); }));
        const auto stoppingAt = std::chrono::steady_clock::now();
        service.reset();
        const auto stopElapsed = std::chrono::steady_clock::now() - stoppingAt;
        ASSERT_TRUE(observedCancellation.load(std::memory_order_acquire));
        ASSERT_TRUE(stopElapsed < std::chrono::seconds(1));
    }
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

TEST(UpdateService, ManifestRaceUsesFirstSuccessAndCancelsSlowSources) {
    namespace fs = std::filesystem;
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path root = fs::temp_directory_path() /
        ("dice_next_update_race_" + std::to_string(nonce));
    fs::create_directories(root);
    {
        ScopedCurrentPath currentPath(root);
        std::ofstream("update-mirrors.json", std::ios::binary)
            << R"json({"mirrors":["https://slow.example"]})json";
        dice::ConfigManager config((root / "config").string());
        config.set<std::string>("update/source", "auto");
        std::atomic<bool> slowStarted{false};
        std::atomic<bool> slowCancelled{false};
        std::mutex pathsMutex;
        std::vector<fs::path> outputPaths;
        const std::string manifest = validManifestForCurrentPlatform();
        auto fetch = [&](const std::string& url, const fs::path& output, std::uint64_t,
                         int, std::string& error,
                         const UpdateService::CancellationCheck& cancelled) {
            {
                std::lock_guard<std::mutex> lock(pathsMutex);
                outputPaths.push_back(output.filename());
            }
            if (url.rfind("https://slow.example/", 0) == 0) {
                slowStarted.store(true, std::memory_order_release);
                while (!cancelled()) std::this_thread::sleep_for(std::chrono::milliseconds(10));
                slowCancelled.store(true, std::memory_order_release);
                error = "cancelled";
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            fs::create_directories(output.parent_path());
            std::ofstream(output, std::ios::binary) << manifest;
            return true;
        };

        UpdateService service(config, [] {}, UpdateService::NotifyCallback{},
                              ContainerEnvironment{}, fetch);
        std::string error;
        const auto startedAt = std::chrono::steady_clock::now();
        ASSERT_TRUE(service.requestCheck(true, error));
        ASSERT_TRUE(waitUntil([&] {
            const auto phase = service.status().value("phase", std::string());
            return phase == "available" || phase == "up_to_date";
        }));
        const auto elapsed = std::chrono::steady_clock::now() - startedAt;
        ASSERT_TRUE(slowStarted.load(std::memory_order_acquire));
        ASSERT_TRUE(slowCancelled.load(std::memory_order_acquire));
        ASSERT_TRUE(elapsed < std::chrono::seconds(1));
        {
            std::lock_guard<std::mutex> lock(pathsMutex);
            ASSERT_EQ(outputPaths.size(), static_cast<std::size_t>(2));
            ASSERT_NE(outputPaths[0], outputPaths[1]);
            const std::regex uniqueName(R"(^manifest-[0-9]+-[0-9a-f]+-[0-9]+\.json$)");
            ASSERT_TRUE(std::regex_match(outputPaths[0].string(), uniqueName));
            ASSERT_TRUE(std::regex_match(outputPaths[1].string(), uniqueName));
        }
    }
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

namespace {

std::string manifestWithVersion(const std::string& version) {
    auto manifest = nlohmann::json::parse(downloadManifest());
    manifest["version"] = version;
    manifest["tag"] = "v" + version + "-beta.900";
    return manifest.dump();
}

std::string latestTag(UpdateService& service) {
    const auto status = service.status();
    if (!status["latest"].is_object()) return {};
    return status["latest"].value("tag", std::string());
}

bool checkFinished(UpdateService& service) {
    const auto phase = service.status().value("phase", std::string());
    return phase == "available" || phase == "up_to_date" || phase == "error";
}

const char* kOfficialMirrors =
    R"json({"official":"https://official.example","mirrors":["https://fast.example"]})json";

}  // namespace

TEST(UpdateService, ThirdPartyManifestIsIgnoredWhileGithubAnswers) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json", kOfficialMirrors);
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "auto");
    std::atomic<bool> officialAsked{false};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck&) {
        if (url.rfind("https://official.example", 0) == 0) officialAsked.store(true);
        if (url.rfind("https://fast.example", 0) == 0) {
            writeResponse(output, manifestWithVersion("98.0.0")); // forged, and first
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        writeResponse(output, downloadManifest());
        return true;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return checkFinished(service); }));
    ASSERT_EQ(latestTag(service), std::string("v99.0.0-beta.900"));
    ASSERT_FALSE(officialAsked.load()); // GitHub answered within the official mirror's head start
}

TEST(UpdateService, OfficialMirrorServesManifestAsSoonAsGithubFails) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json", kOfficialMirrors);
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "auto");
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string& error, const UpdateService::CancellationCheck&) {
        if (url.rfind("https://fast.example", 0) == 0) {
            writeResponse(output, manifestWithVersion("98.0.0"));
            return true;
        }
        if (url.rfind("https://official.example", 0) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            writeResponse(output, downloadManifest());
            return true;
        }
        error = "connection refused";
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    const auto started = std::chrono::steady_clock::now();
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return checkFinished(service); }));
    ASSERT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1500));
    ASSERT_EQ(latestTag(service), std::string("v99.0.0-beta.900"));
    ASSERT_TRUE(service.status()["source"].get<std::string>().find("official.example") != std::string::npos);
}

TEST(UpdateService, ThirdPartyManifestIsUsedOnlyWhenTrustedSourcesFail) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json", kOfficialMirrors);
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "auto");
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string& error, const UpdateService::CancellationCheck&) {
        if (url.rfind("https://fast.example", 0) == 0) {
            writeResponse(output, manifestWithVersion("98.0.0"));
            return true;
        }
        error = url.rfind("https://official.example", 0) == 0 ? "official down" : "github down";
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return checkFinished(service); }, std::chrono::seconds(5)));
    ASSERT_EQ(latestTag(service), std::string("v98.0.0-beta.900"));
}

TEST(UpdateService, FailedCheckAlwaysListsGithubAndTheOfficialMirror) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json",
        R"json({"official":"https://official.example","mirrors":["https://m1.example","https://m2.example","https://m3.example","https://m4.example","https://m5.example","https://m6.example"]})json");
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "auto");
    auto fetch = [&](const std::string& url, const std::filesystem::path&, std::uint64_t,
                     int, std::string& error, const UpdateService::CancellationCheck&) {
        // Third-party mirrors fail first; GitHub's own error must still show.
        if (url.rfind("https://github.com", 0) == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            error = "github unreachable";
        } else {
            error = "mirror unreachable";
        }
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return checkFinished(service); }, std::chrono::seconds(5)));
    const auto message = service.status()["error"].get<std::string>();
    ASSERT_TRUE(message.find("GitHub：github unreachable") != std::string::npos);
    ASSERT_TRUE(message.find("official.example") != std::string::npos);
}

TEST(UpdateService, OfficialMirrorDownloadsLastAndInParallelRanges) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json", kOfficialMirrors);
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "auto");
    std::string payload;
    for (int i = 0; i < 1000; ++i) payload.push_back(static_cast<char>('a' + i % 26));
    unsigned char digest[EVP_MAX_MD_SIZE]{};
    unsigned int length = 0;
    ASSERT_EQ(EVP_Digest(payload.data(), payload.size(), digest, &length, EVP_sha256(), nullptr), 1);
    std::ostringstream hex;
    for (unsigned int i = 0; i < length; ++i) hex << std::hex << std::setw(2) << std::setfill('0') << unsigned(digest[i]);
    auto manifest = nlohmann::json::parse(downloadManifest());
    manifest["assets"][0]["size"] = payload.size();
    manifest["assets"][0]["sha256"] = hex.str();

    std::mutex mutex;
    std::vector<std::string> wholeAttempts;
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ranges;
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string& error, const UpdateService::CancellationCheck&) {
        if (url.find("update-manifest.json") != std::string::npos) {
            if (url.rfind("https://github.com", 0) != 0) return false;
            writeResponse(output, manifest.dump());
            return true;
        }
        if (url == "https://official.example/update-mirrors.json") return false;
        std::lock_guard<std::mutex> lock(mutex);
        wholeAttempts.push_back(url.substr(0, url.find("/https://")));
        error = "unreachable";
        return false;
    };
    auto rangeFetch = [&](const std::string& url, const std::filesystem::path& output,
                          std::uint64_t first, std::uint64_t last, int, std::string& error,
                          const UpdateService::CancellationCheck&) {
        if (url.rfind("https://official.example/https://github.com/", 0) != 0) {
            error = "unexpected range source";
            return false;
        }
        {
            std::lock_guard<std::mutex> lock(mutex);
            ranges.emplace_back(first, last);
        }
        writeResponse(output, payload.substr(first, last - first + 1));
        return true;
    };
    auto policy = quickDownloadPolicy();
    policy.segmentThreshold = 1;
    policy.officialSegments = 8;
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, policy, {}, rangeFetch);
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }, std::chrono::seconds(5)));
    const auto status = service.status();
    ASSERT_TRUE(status["error"].get<std::string>().find("SHA-256") == std::string::npos);
    std::lock_guard<std::mutex> lock(mutex);
    // GitHub and the third-party mirror are tried before the official mirror.
    ASSERT_EQ(wholeAttempts.size(), static_cast<std::size_t>(2));
    ASSERT_EQ(wholeAttempts[0], std::string("https://github.com/DiceZone/Dice-Next/releases/download/v99.0.0-beta.900/test-update.zip"));
    ASSERT_EQ(wholeAttempts[1], std::string("https://fast.example"));
    ASSERT_EQ(ranges.size(), static_cast<std::size_t>(8));
    std::sort(ranges.begin(), ranges.end());
    std::uint64_t next = 0;
    for (const auto& [first, last] : ranges) {
        ASSERT_EQ(first, next);
        next = last + 1;
    }
    ASSERT_EQ(next, static_cast<std::uint64_t>(payload.size()));
    if (status["phase"].get<std::string>() == "downloaded") {
        std::ifstream input(fixture.root / "updates" / "downloads" / "test-update.zip", std::ios::binary);
        const std::string stored((std::istreambuf_iterator<char>(input)), std::istreambuf_iterator<char>());
        ASSERT_EQ(stored, payload);
    }
}

namespace {

// Downloads once through GitHub, an official mirror and three bundled mirrors,
// all failing, and reports the order in which they were tried.
struct MirrorOrderCase {
    std::string source = "auto";
    std::string served;                 // update-mirrors.json of the official mirror; empty = unreachable
    std::vector<std::string> answering; // hosts that deliver the manifest, before GitHub does
    bool githubAnswers = true;
};

std::vector<std::string> triedSources(const MirrorOrderCase& c, int* listRequests = nullptr) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json", R"json({"official":"https://official.example",
        "mirrors":["https://a.example","https://b.example","https://c.example"]})json");
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", c.source);
    config.set<std::string>("update/custom_mirror", "https://custom.example");
    std::mutex mutex;
    std::vector<std::string> tried;
    std::atomic<int> lists{0};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string& error, const UpdateService::CancellationCheck&) {
        const std::string host = url.substr(8, url.find('/', 8) - 8);
        error = "unreachable";
        if (url == "https://official.example/update-mirrors.json") {
            ++lists;
            if (c.served.empty()) return false;
            writeResponse(output, c.served);
            return true;
        }
        if (url.find("update-manifest.json") != std::string::npos) {
            const bool mirror = std::find(c.answering.begin(), c.answering.end(), host) != c.answering.end();
            if (host == "github.com" ? !c.githubAnswers : host.size() == 9 && !mirror) return false;
            if (!mirror) std::this_thread::sleep_for(std::chrono::milliseconds(150));
            writeResponse(output, downloadManifest());
            return true;
        }
        std::lock_guard<std::mutex> lock(mutex);
        tried.push_back(host);
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    if (service.requestCheck(true, error) &&
        waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }, std::chrono::seconds(5)) &&
        service.requestDownload(error)) {
        waitUntil([&] { return downloadFinished(service); }, std::chrono::seconds(5));
    }
    if (listRequests) *listRequests = lists.load();
    std::lock_guard<std::mutex> lock(mutex);
    return tried;
}

using Hosts = std::vector<std::string>;
const char* kServedMirrors =
    R"json({"schema":1,"mirrors":["https://c.example","https://new.example/","http://plain.example","https://a.example"]})json";

}  // namespace

TEST(UpdateMirrorOrder, FollowsTheOfficialMirrorsRecommendation) {
    MirrorOrderCase c;
    c.served = kServedMirrors;
    // "b" is no longer listed; GitHub and the official mirror keep their places.
    ASSERT_TRUE(triedSources(c) == (Hosts{"github.com", "c.example", "new.example", "a.example", "official.example"}));
    c.source = "mirror";
    ASSERT_TRUE(triedSources(c) == (Hosts{"c.example", "new.example", "a.example", "official.example"}));
}

TEST(UpdateMirrorOrder, WhatThisMachineSawComesBeforeTheRecommendation) {
    MirrorOrderCase c;
    c.served = kServedMirrors;
    // "a" answered here before GitHub while "c" did not; "new" was never asked.
    c.answering = {"a.example"};
    ASSERT_TRUE(triedSources(c) == (Hosts{"new.example", "a.example", "github.com", "c.example", "official.example"}));
    c.githubAnswers = false;
    ASSERT_TRUE(triedSources(c) == (Hosts{"new.example", "a.example", "github.com", "c.example", "official.example"}));
}

TEST(UpdateMirrorOrder, UsesTheBundledMirrorsWhenTheRecommendationIsUnusable) {
    MirrorOrderCase c;
    for (const char* served : {"", "<html>", "[]", R"({"mirrors":["https://c.example"]})",
             R"({"schema":2,"mirrors":["https://c.example"]})", R"({"schema":"1","mirrors":["https://c.example"]})",
             R"({"schema":1,"mirrors":"https://c.example"})", R"({"schema":1,"mirrors":[1,"http://c.example"]})"}) {
        c.served = served;
        ASSERT_TRUE(triedSources(c) == (Hosts{"github.com", "a.example", "b.example", "c.example", "official.example"}));
    }
}

TEST(UpdateMirrorOrder, IsNotReadWhenMirrorsAreNotUsed) {
    MirrorOrderCase c;
    c.served = kServedMirrors;
    int requests = 0;
    c.source = "direct";
    ASSERT_TRUE(triedSources(c, &requests) == (Hosts{"github.com"}));
    ASSERT_EQ(requests, 0);
    c.source = "custom";
    ASSERT_TRUE(triedSources(c, &requests) == (Hosts{"custom.example"}));
    ASSERT_EQ(requests, 0);
}

TEST(UpdateMirrorOrder, ARecommendedMirrorIsStillLeftWhenItIsSlowHere) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json", R"json({"official":"https://official.example",
        "mirrors":["https://b.example","https://a.example"]})json");
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "mirror");
    std::atomic<bool> slowTried{false}, nextTried{false};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string& error, const UpdateService::CancellationCheck& shouldCancel) {
        if (url == "https://official.example/update-mirrors.json") {
            writeResponse(output, R"({"schema":1,"mirrors":["https://a.example","https://b.example"]})");
            return true;
        }
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, largeDownloadManifest());
            return url.rfind("https://official.example", 0) == 0;
        }
        if (url.rfind("https://a.example", 0) == 0) {
            slowTried.store(!nextTried.load());
            return trickle(output, shouldCancel);
        }
        if (url.rfind("https://b.example", 0) == 0) nextTried.store(slowTried.load());
        error = "unreachable";
        return false;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, slowDetectingPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }, std::chrono::seconds(5)));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }, std::chrono::seconds(5)));
    ASSERT_TRUE(slowTried.load());
    ASSERT_TRUE(nextTried.load());
    ASSERT_TRUE(service.status()["error"].get<std::string>().find("download too slow") != std::string::npos);
}

TEST(UpdateMirrorOrder, CancellingWhileTheListIsReadStopsTheDownload) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "update-mirrors.json", kOfficialMirrors);
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "auto");
    std::atomic<bool> reading{false}, transferred{false};
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck& shouldCancel) {
        if (url == "https://official.example/update-mirrors.json") {
            reading.store(true);
            while (!shouldCancel()) std::this_thread::sleep_for(std::chrono::milliseconds(5));
            return false;
        }
        if (url.find("update-manifest.json") == std::string::npos) {
            transferred.store(true);
            return false;
        }
        writeResponse(output, downloadManifest());
        return true;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return reading.load(); }));
    ASSERT_TRUE(service.requestCancelDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
    ASSERT_EQ(service.status()["phase"].get<std::string>(), std::string("cancelled"));
    ASSERT_FALSE(transferred.load());
}

namespace {

void ageBy(const std::filesystem::path& path, std::chrono::hours age) {
    std::filesystem::last_write_time(path, std::filesystem::file_time_type::clock::now() - age);
}

}  // namespace

TEST(UpdateService, StartupKeepsOnlyTheLatestPackageBackupAndFailedStage) {
    DownloadFixture fixture;
    const auto updates = fixture.root / "updates";
    writeResponse(updates / "downloads" / "DiceNext-2.9.0-windows-amd64.zip", "old");
    writeResponse(updates / "downloads" / "DiceNext-3.0.0-windows-amd64.zip", "older");
    writeResponse(updates / "downloads" / "DiceNext-3.0.1-windows-amd64.zip", "newest");
    writeResponse(updates / "downloads" / "DiceNext-3.0.1-windows-amd64.zip.part-1-2", "x");
    ageBy(updates / "downloads" / "DiceNext-2.9.0-windows-amd64.zip", std::chrono::hours(48));
    ageBy(updates / "downloads" / "DiceNext-3.0.0-windows-amd64.zip", std::chrono::hours(24));
    writeResponse(updates / "rollbacks" / "20261101-000000" / "app" / "dice-next-core.exe", "v1");
    writeResponse(updates / "rollbacks" / "20261201-000000" / "app" / "dice-next-core.exe", "v2");
    ageBy(updates / "rollbacks" / "20261101-000000", std::chrono::hours(24 * 30));
    writeResponse(updates / "failed-1" / "update.json", "{}");
    writeResponse(updates / "failed-2" / "update.json", "{}");
    ageBy(updates / "failed-1", std::chrono::hours(24));
    for (const char* leftover : {"tmp", "extract-1", "pending-new-1", "pending-old-1"})
        writeResponse(updates / leftover / "file", "x");
    writeResponse(updates / "pending" / "update.json", "{}");
    writeResponse(updates / "manager.lock", "");

    dice::ConfigManager config((fixture.root / "config").string());
    config.set<bool>("update/auto_check", false);
    UpdateService service(config, [] {}, {}, ContainerEnvironment{});
    ASSERT_TRUE(waitUntil([&] { return !std::filesystem::exists(updates / "downloads" / "DiceNext-2.9.0-windows-amd64.zip"); }));
    ASSERT_TRUE(waitUntil([&] { return !std::filesystem::exists(updates / "pending-old-1"); }));

    EXPECT_FALSE(std::filesystem::exists(updates / "downloads" / "DiceNext-3.0.0-windows-amd64.zip"));
    EXPECT_FALSE(std::filesystem::exists(updates / "downloads" / "DiceNext-3.0.1-windows-amd64.zip.part-1-2"));
    EXPECT_TRUE(std::filesystem::exists(updates / "downloads" / "DiceNext-3.0.1-windows-amd64.zip"));
    EXPECT_FALSE(std::filesystem::exists(updates / "rollbacks" / "20261101-000000"));
    EXPECT_TRUE(std::filesystem::exists(updates / "rollbacks" / "20261201-000000" / "app" / "dice-next-core.exe"));
    EXPECT_FALSE(std::filesystem::exists(updates / "failed-1"));
    EXPECT_TRUE(std::filesystem::exists(updates / "failed-2"));
    for (const char* leftover : {"tmp", "extract-1", "pending-new-1", "pending-old-1"})
        EXPECT_FALSE(std::filesystem::exists(updates / leftover));
    EXPECT_TRUE(std::filesystem::exists(updates / "pending" / "update.json"));
    EXPECT_TRUE(std::filesystem::exists(updates / "manager.lock"));
}

TEST(UpdateService, InterruptedTransactionKeepsEveryBackup) {
    DownloadFixture fixture;
    const auto updates = fixture.root / "updates";
    writeResponse(updates / "rollbacks" / "a" / "lib" / "x", "1");
    writeResponse(updates / "rollbacks" / "b" / "lib" / "x", "2");
    ageBy(updates / "rollbacks" / "a", std::chrono::hours(24));
    writeResponse(updates / "transaction.json", "{}");
    writeResponse(updates / "tmp" / "file", "x");

    dice::ConfigManager config((fixture.root / "config").string());
    config.set<bool>("update/auto_check", false);
    UpdateService service(config, [] {}, {}, ContainerEnvironment{});
    ASSERT_TRUE(waitUntil([&] { return !std::filesystem::exists(updates / "tmp"); }));
    EXPECT_TRUE(std::filesystem::exists(updates / "rollbacks" / "a" / "lib" / "x"));
    EXPECT_TRUE(std::filesystem::exists(updates / "rollbacks" / "b" / "lib" / "x"));
}

TEST(UpdateService, VerifiedDownloadReplacesPackagesOfEarlierReleases) {
    DownloadFixture fixture;
    writeResponse(fixture.root / "updates" / "downloads" / "DiceNext-3.0.1-windows-amd64.zip", "previous");
    dice::ConfigManager config((fixture.root / "config").string());
    config.set<std::string>("update/source", "direct");
    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck&) {
        writeResponse(output, url.find("update-manifest.json") != std::string::npos ? downloadManifest() : "abc");
        return true;
    };
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());
    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["updateAvailable"].get<bool>(); }));
    // Still present: one package is always kept until a newer one is verified.
    ASSERT_TRUE(std::filesystem::exists(fixture.root / "updates" / "downloads" / "DiceNext-3.0.1-windows-amd64.zip"));
    ASSERT_TRUE(service.requestDownload(error));
    ASSERT_TRUE(waitUntil([&] { return downloadFinished(service); }));
    EXPECT_TRUE(std::filesystem::is_regular_file(fixture.root / "updates" / "downloads" / "test-update.zip"));
    EXPECT_FALSE(std::filesystem::exists(fixture.root / "updates" / "downloads" / "DiceNext-3.0.1-windows-amd64.zip"));
}

TEST(UpdateService, StaleAlreadyInstalledPackageIsCleanedAutomatically) {
    ScheduledUpdateFixture fixture;
    const auto pending = fixture.root / "updates" / "pending";
    const auto cached = fixture.root / "updates" / "downloads" / "DiceNext-installed.zip";
    writeResponse(cached, "already-installed-archive");
    writeResponse(pending / "update.json", nlohmann::json{
        {"tag", dice::releaseTag()},
        {"version", dice::versionString()},
        {"build", dice::buildNumber()},
        {"asset_name", "DiceNext-installed.zip"},
        {"asset_size", 25},
        {"install_plan_enabled", false}
    }.dump());

    dice::ConfigManager config((fixture.root / "config").string());
    config.set<bool>("update/auto_check", false);
    UpdateService service(config, [] {}, {}, ContainerEnvironment{});

    const auto status = service.status();
    EXPECT_FALSE(status["pending"].get<bool>());
    EXPECT_EQ(status["pendingTag"].get<std::string>(), "");
    EXPECT_EQ(status["pendingAssetName"].get<std::string>(), "");
    EXPECT_FALSE(std::filesystem::exists(pending));
    EXPECT_FALSE(std::filesystem::exists(cached));

    std::string error;
    EXPECT_FALSE(service.requestInstall(error));
}

TEST(UpdateService, OutdatedStagedPackageCannotBeInstalledWhenNewerReleaseExists) {
    ScheduledUpdateFixture fixture;
    const auto pending = fixture.root / "updates" / "pending";
    writeResponse(pending / "update.json", nlohmann::json{
        {"tag", "v99.0.0-beta.900"},
        {"version", "99.0.0"},
        {"build", 900},
        {"asset_name", "DiceNext-v99.0.0-beta.900-linux-amd64.tar.gz"},
        {"asset_size", 123456},
        {"install_plan_enabled", true}
    }.dump());

    const std::string newerManifest = nlohmann::json{
        {"schema", 1},
        {"repository", "DiceZone/Dice-Next"},
        {"tag", "v99.0.0-beta.950"},
        {"version", "99.0.0"},
        {"build", 950},
        {"prerelease", true},
        {"published_at", "2026-04-02T00:00:00Z"},
        {"release_url", "https://example.invalid/release/950"},
        {"assets", nlohmann::json::array({{
            {"os", currentOs()},
            {"arch", currentArch()},
            {"name", "DiceNext-v99.0.0-beta.950.zip"},
            {"size", 3},
            {"sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"},
            {"url", "https://github.com/DiceZone/Dice-Next/releases/download/v99.0.0-beta.950/test-update.zip"}
        }})}
    }.dump();

    auto fetch = [&](const std::string& url, const std::filesystem::path& output, std::uint64_t,
                     int, std::string&, const UpdateService::CancellationCheck&) {
        if (url.find("update-manifest.json") != std::string::npos) {
            writeResponse(output, newerManifest);
            return true;
        }
        return false;
    };

    dice::ConfigManager config((fixture.root / "config").string());
    config.set<bool>("update/auto_check", false);
    config.set<std::string>("update/auto_action", "notify");
    config.set<std::string>("update/source", "direct");
    UpdateService service(config, [] {}, {}, ContainerEnvironment{}, fetch, quickDownloadPolicy());

    std::string error;
    ASSERT_TRUE(service.requestCheck(true, error));
    ASSERT_TRUE(waitUntil([&] { return service.status()["checkedAt"].get<std::int64_t>() > 0; }));

    const auto status = service.status();
    EXPECT_TRUE(status["pending"].get<bool>());
    EXPECT_EQ(status["pendingTag"].get<std::string>(), "v99.0.0-beta.900");
    EXPECT_EQ(status["pendingAssetName"].get<std::string>(), "DiceNext-v99.0.0-beta.900-linux-amd64.tar.gz");
    EXPECT_EQ(status["pendingAssetSize"].get<std::uint64_t>(), 123456u);
    EXPECT_FALSE(status["pendingMatchesLatest"].get<bool>());
    EXPECT_EQ(status["phase"].get<std::string>(), "available");
    EXPECT_EQ(status["scheduledInstallAt"].get<std::int64_t>(), 0);
    EXPECT_FALSE(service.requestInstall(error));
    EXPECT_FALSE(error.empty());
}

TEST(UpdateService, ClearPendingDeletesStagedFilesAndResetsStatus) {
    ScheduledUpdateFixture fixture;
    const auto pending = fixture.root / "updates" / "pending";
    const auto cached = fixture.root / "updates" / "downloads" / "DiceNext-v99.0.0-beta.900.zip";
    writeResponse(cached, "cached-package-bytes");
    writeResponse(pending / "update.json", nlohmann::json{
        {"tag", "v99.0.0-beta.900"},
        {"version", "99.0.0"},
        {"build", 900},
        {"asset_name", "DiceNext-v99.0.0-beta.900.zip"},
        {"asset_size", 20},
        {"install_plan_enabled", false}
    }.dump());

    dice::ConfigManager config((fixture.root / "config").string());
    config.set<bool>("update/auto_check", false);
    UpdateService service(config, [] {}, {}, ContainerEnvironment{});

    ASSERT_TRUE(service.status()["pending"].get<bool>());
    ASSERT_EQ(service.status()["pendingAssetName"].get<std::string>(), "DiceNext-v99.0.0-beta.900.zip");

    std::string error;
    ASSERT_TRUE(service.clearPending(error));
    EXPECT_FALSE(std::filesystem::exists(pending));
    EXPECT_FALSE(std::filesystem::exists(cached));

    const auto after = service.status();
    EXPECT_FALSE(after["pending"].get<bool>());
    EXPECT_EQ(after["pendingTag"].get<std::string>(), "");
    EXPECT_EQ(after["pendingAssetName"].get<std::string>(), "");
    EXPECT_EQ(after["pendingAssetSize"].get<std::uint64_t>(), 0u);
    EXPECT_FALSE(after["pendingMatchesLatest"].get<bool>());
    EXPECT_EQ(after["phase"].get<std::string>(), "idle");
}
