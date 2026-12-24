#pragma once

#include "../config/config_manager.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

namespace dice::update {

struct ReleaseAsset {
    std::string os;
    std::string arch;
    std::string name;
    std::string sha256;
    std::uint64_t size = 0;
};

struct ReleaseManifest {
    int schema = 0;
    std::string repository;
    std::string tag;
    std::string version;
    int build = 0;
    bool prerelease = false;
    std::string publishedAt;
    std::string releaseUrl;
    std::string releaseNotes;
    std::vector<ReleaseAsset> assets;
};

bool parseReleaseManifest(const std::string& text, ReleaseManifest& manifest, std::string& error,
                          bool flutterAndroid = false);
int compareRelease(const std::string& leftVersion, int leftBuild,
                   const std::string& rightVersion, int rightBuild);
const ReleaseAsset* selectAsset(const ReleaseManifest& manifest,
                                const std::string& os, const std::string& arch);
bool archiveEntrySafe(const std::string& entry);
std::vector<std::string> missingWindowsPackageComponents(
    const std::filesystem::path& packageRoot);
std::string buildMirroredUrl(const std::string& originalUrl, const std::string& mirror);
std::vector<std::string> githubAssetNameCandidates(const std::string& manifestName);
std::string currentOs();
std::string currentArch();
bool looksLikeAndroidApk(const std::filesystem::path& path);
bool prepareApkUpdateStage(const std::filesystem::path& archive,
                           const ReleaseManifest& manifest, std::string& error);
// Renames a directory. Windows refuses that while another program has any file
// inside open, as antivirus software does with files that were just extracted,
// so there it is tried again for up to [patience].
std::error_code renameUpdateDirectory(const std::filesystem::path& from,
                                      const std::filesystem::path& to,
                                      const std::function<bool()>& cancelled = {},
                                      std::chrono::milliseconds patience = std::chrono::seconds(10));

struct ContainerDetectionInput {
    std::string diceNextMarker;
    std::string dotnetMarker;
    std::string standardMarker;
    std::string systemdMarker;
    std::string kubernetesServiceHost;
    std::string windowsSandboxMount;
    bool dockerEnvFile = false;
    bool containerEnvFile = false;
    std::string cgroup;
    std::string mountInfo;
};

struct ContainerEnvironment {
    bool detected = false;
    std::string type;
    std::string evidence;
};

ContainerEnvironment detectContainerEnvironment(const ContainerDetectionInput& input);
ContainerEnvironment detectContainerEnvironment();

struct DownloadPolicy {
    std::chrono::milliseconds idleTimeout{60000};
    std::chrono::milliseconds attemptTimeout{20 * 60 * 1000};
    std::chrono::milliseconds pollInterval{250};
    // The official mirror's CDN caps each connection (5 Mbit/s), so packages
    // from it are fetched as this many byte ranges at once. Keep it small:
    // more parallel connections per client get the address rate-limited.
    int officialSegments = 8;
    std::uint64_t segmentThreshold = 4ULL * 1024ULL * 1024ULL;
    int segmentAttempts = 3;
    // A source that keeps trickling data never trips idleTimeout. When another
    // source is still left to try, give up on one whose speed over the last
    // slowWindow would need longer than slowEta to finish the package.
    std::chrono::milliseconds slowWindow{30000};
    std::chrono::milliseconds slowEta{5 * 60 * 1000};
};

class UpdateService {
public:
    using Json = nlohmann::json;
    using NotifyCallback = std::function<void(const std::string& event, const std::string& message)>;
    using CancellationCheck = std::function<bool()>;
    using Clock = std::function<std::int64_t()>;
    using FetchCallback = std::function<bool(
        const std::string& url, const std::filesystem::path& output,
        std::uint64_t maxBytes, int timeoutSeconds, std::string& error,
        const CancellationCheck& cancelled)>;
    // Fetches bytes [first, last] of url into output; must fail rather than
    // write anything but exactly that slice.
    using RangeFetchCallback = std::function<bool(
        const std::string& url, const std::filesystem::path& output,
        std::uint64_t first, std::uint64_t last, int timeoutSeconds, std::string& error,
        const CancellationCheck& cancelled)>;

    UpdateService(ConfigManager& config, std::function<void()> restart,
                  NotifyCallback notify = {},
                  ContainerEnvironment container = detectContainerEnvironment(),
                  FetchCallback fetch = {}, DownloadPolicy downloadPolicy = {}, Clock clock = {},
                  RangeFetchCallback rangeFetch = {});
    ~UpdateService();

    UpdateService(const UpdateService&) = delete;
    UpdateService& operator=(const UpdateService&) = delete;

    Json status() const;
    bool updateSettings(const Json& values, std::string& error);
    bool requestCheck(bool force, std::string& error);
    bool requestDownload(std::string& error);
    bool requestInstall(std::string& error);
    bool clearPending(std::string& error);
    bool requestManualRestart(std::string& error);
    bool requestCancelDownload(std::string& error);
    void tick();

private:
    enum class Job { none, check, download, install };

    struct Settings {
        bool autoCheck = true;
        int intervalHours = 6;
        std::string action = "notify";
        bool scheduledInstall = false;
        std::string installTime = "04:00";
        std::string source = "auto";
        std::string customMirror;
    };

    struct Source {
        std::string prefix;
        std::string label;
        long long latencyMs = 0;
        // Delivered the manifest during the last check from this machine.
        bool answered = false;
        // Only GitHub, the DiceZone mirror and a mirror the owner typed in are
        // trusted to say which packages (and SHA-256) to install. Third-party
        // mirrors serve the manifest only when none of those answers.
        bool trusted = false;
        bool official = false;
        int startDelayMs = 0;
    };

    struct ProbeResult {
        bool ok = false;
        Source source;
        ReleaseManifest manifest;
        std::string error;
    };

    Settings settings() const;
    bool downloadSupported() const;
    bool installSupported() const;
    bool scheduledInstallSupported() const;
    std::string containerUpdateError() const;
    bool isBusyLocked() const;
    bool queueJobLocked(Job job, const std::string& phase, std::string& error);
    void workerLoop();
    void doCheck(bool force);
    void doDownload();
    void doInstall();
    void processInstallResult();
    // Deletes packages, backups and leftovers in updates/ that no update needs.
    void cleanupUpdateFiles();
    bool reconcilePendingLocked(const Settings& current, std::string& error, bool arm = false);
    void clearPendingStateLocked();
    bool removePendingFilesLocked(std::string& error);
    std::int64_t now() const;
    void emitNotification(const std::string& event, const std::string& message) const;

    // [mirrors] replaces the third-party mirrors shipped with the package.
    std::vector<Source> configuredSources(const Settings& settings,
                                          const std::vector<std::string>& mirrors = {}) const;
    // The third-party mirrors DiceZone's mirror maintains, recommended ones
    // first; empty when the settings do not use them or it cannot be read.
    std::vector<std::string> recommendedMirrors() const;
    std::string fetchText(const std::string& url, std::uint64_t maxBytes, int timeoutSeconds,
                          std::string& error, const CancellationCheck& cancelled) const;
    ProbeResult probeManifest(const Source& source,
                              const CancellationCheck& cancelled = {}) const;
    std::vector<ProbeResult> raceManifestSources(const std::vector<Source>& sources) const;
    bool downloadAsset(const ReleaseManifest& manifest, const ReleaseAsset& asset,
                       const std::vector<Source>& sources, std::filesystem::path& archive,
                       std::string& usedSource, std::string& error);
    bool prepareStage(const std::filesystem::path& archive,
                             const ReleaseManifest& manifest, std::string& error);

    static bool fetchToFile(const std::string& url, const std::filesystem::path& output,
                            std::uint64_t maxBytes, int timeoutSeconds, std::string& error,
                            const CancellationCheck& cancelled = {});
    static bool fetchRangeToFile(const std::string& url, const std::filesystem::path& output,
                                 std::uint64_t first, std::uint64_t last, int timeoutSeconds,
                                 std::string& error, const CancellationCheck& cancelled = {});
    bool fetchSegmented(const std::string& url, const std::filesystem::path& output,
                        std::uint64_t size, int timeoutSeconds, std::string& error,
                        const CancellationCheck& cancelled,
                        const std::function<void(std::uint64_t)>& progress);
    static bool sha256File(const std::filesystem::path& file, std::string& digest,
                           std::string& error,
                           const CancellationCheck& cancelled = {});
    static std::string sourceLabel(const std::string& prefix);

    ConfigManager& config_;
    std::function<void()> restart_;
    NotifyCallback notify_;
    ContainerEnvironment container_;
    FetchCallback fetch_;
    DownloadPolicy downloadPolicy_;
    Clock clock_;
    RangeFetchCallback rangeFetch_;

    mutable std::mutex mutex_;
    std::condition_variable wake_;

    Job job_ = Job::none;
    bool forceCheck_ = false;
    std::atomic<bool> stopping_{false};
    std::atomic<bool> downloadCancelled_{false};
    bool downloadActive_ = false;

    std::string phase_ = "idle";
    std::string error_;
    std::string activeSource_;
    std::uint64_t downloadedBytes_ = 0;
    std::uint64_t totalBytes_ = 0;
    std::int64_t checkedAt_ = 0;
    bool hasLatest_ = false;
    bool updateAvailable_ = false;
    bool automaticDownload_ = false;
    bool installResultProcessed_ = false;
    bool scheduledInstallJob_ = false;
    std::int64_t scheduledInstallAt_ = 0;
    std::string pendingTag_;
    std::string pendingVersion_;
    int pendingBuild_ = -1;
    std::string pendingAssetName_;
    std::uint64_t pendingAssetSize_ = 0;
    bool pendingValid_ = false;
    ReleaseManifest latest_;
    std::vector<Source> sourceOrder_;
    std::int64_t sourceCacheUntil_ = 0;
    std::thread worker_;
};

}  // namespace dice::update
