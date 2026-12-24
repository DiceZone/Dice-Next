#include "update_service.h"

#include "../common/logger.h"
#include "../common/libcurl_http.h"
#include "../common/subprocess.h"
#include "../common/version.h"
#include "../common/utils.h"
#include "../common/update_schedule.h"
#include "update_archive.h"
#include "update_notes.h"
#ifndef _WIN32
#include "../platform/posix_update.h"
#endif
#if defined(__ANDROID__)
#include "../platform/android_host.h"
#endif

#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <deque>
#include <fstream>
#include <future>
#include <iomanip>
#include <random>
#include <regex>
#include <sstream>
#include <system_error>

#if defined(_WIN32)
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace dice::update {
namespace fs = std::filesystem;

namespace {

constexpr const char* kRepository = "DiceZone/Dice-Next";
constexpr const char* kLatestManifestUrl =
    "https://github.com/DiceZone/Dice-Next/releases/latest/download/update-manifest.json";
constexpr std::uint64_t kManifestLimit = 2ULL * 1024ULL * 1024ULL;
constexpr std::uint64_t kMaximumAssetSize = 1024ULL * 1024ULL * 1024ULL;
constexpr std::int64_t kMirrorCacheSeconds = 30 * 60;

std::atomic<unsigned long long> g_tempSequence{0};

std::string updaterTemporarySuffix() {
    static const std::string processToken = [] {
        const auto pid =
#if defined(_WIN32)
            static_cast<unsigned long long>(GetCurrentProcessId());
#else
            static_cast<unsigned long long>(getpid());
#endif
        unsigned long long randomValue = 0;
        try {
            std::random_device random;
            randomValue = (static_cast<unsigned long long>(random()) << 32U) ^ random();
        } catch (...) {
            randomValue = static_cast<unsigned long long>(
                std::chrono::steady_clock::now().time_since_epoch().count());
        }
        std::ostringstream value;
        value << pid << '-' << std::hex << randomValue;
        return value.str();
    }();
    return processToken + '-' + std::to_string(g_tempSequence.fetch_add(1));
}

std::int64_t epochSeconds() {
    return static_cast<std::int64_t>(std::time(nullptr));
}

bool writePendingMetadata(const fs::path& path, const nlohmann::json& metadata,
                          std::string& error) {
    const fs::path temporary = path.string() + ".tmp-" + updaterTemporarySuffix();
    {
        std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
        output << metadata.dump(2) << '\n';
        output.close();
        if (!output) {
            error = "cannot persist scheduled update metadata";
            std::error_code ignored;
            fs::remove(temporary, ignored);
            return false;
        }
    }
    std::error_code ec;
#if defined(_WIN32)
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        ec = std::error_code(GetLastError(), std::system_category());
#else
    fs::rename(temporary, path, ec);
#endif
    if (ec) {
        error = "cannot persist scheduled update metadata: " + ec.message();
        fs::remove(temporary, ec);
        return false;
    }
    return true;
}

std::string lower(std::string value) {
    std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return value;
}

std::string environmentValue(const char* name) {
#if defined(_WIN32)
    const DWORD required = GetEnvironmentVariableA(name, nullptr, 0);
    if (required == 0) return {};
    std::string value(static_cast<std::size_t>(required), '\0');
    const DWORD written = GetEnvironmentVariableA(name, value.data(), required);
    if (written == 0 || written >= required) return {};
    value.resize(static_cast<std::size_t>(written));
    return value;
#else
    const char* value = std::getenv(name);
    return value ? std::string(value) : std::string();
#endif
}

std::string readRuntimeProbeFile(const fs::path& path) {
    constexpr std::size_t kLimit = 512 * 1024;
    std::ifstream input(path, std::ios::binary);
    if (!input) return {};
    std::string result;
    std::array<char, 4096> buffer{};
    while (input && result.size() < kLimit) {
        const auto remaining = kLimit - result.size();
        input.read(buffer.data(), static_cast<std::streamsize>(
            std::min<std::size_t>(buffer.size(), remaining)));
        const auto count = input.gcount();
        if (count <= 0) break;
        result.append(buffer.data(), static_cast<std::size_t>(count));
    }
    return result;
}

bool safeFilename(const std::string& value) {
    if (value.empty() || value == "." || value == ".." || value.find("..") != std::string::npos)
        return false;
    static const std::regex pattern(R"(^[A-Za-z0-9._()\-]+$)");
    return std::regex_match(value, pattern);
}

bool safeTag(const std::string& value) {
    static const std::regex pattern(R"(^v[0-9]+\.[0-9]+\.[0-9]+(?:-beta\.[0-9]+|-(?:beta|pre)\([0-9]+\))?$)");
    return value.size() <= 100 && std::regex_match(value, pattern);
}

bool safeHttpsUrl(const std::string& value) {
    if (value.rfind("https://", 0) != 0) return false;
    for (unsigned char ch : value) {
        if (ch <= 0x20 || ch == '"' || ch == '\\' || ch == 0x60 || ch == '$') return false;
    }
    return true;
}

bool parseVersion(const std::string& value, std::array<int, 3>& parts) {
    static const std::regex pattern(R"(^([0-9]+)\.([0-9]+)\.([0-9]+)$)");
    std::smatch match;
    if (!std::regex_match(value, match, pattern)) return false;
    try {
        for (std::size_t i = 0; i < parts.size(); ++i) {
            const long long item = std::stoll(match[i + 1].str());
            if (item < 0 || item > 1000000) return false;
            parts[i] = static_cast<int>(item);
        }
    } catch (...) {
        return false;
    }
    return true;
}

std::string urlEncodeSegment(const std::string& value) {
    std::ostringstream out;
    out << std::uppercase << std::hex;
    for (unsigned char ch : value) {
        if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.' || ch == '~') {
            out << static_cast<char>(ch);
        } else {
            out << '%' << std::setw(2) << std::setfill('0') << static_cast<int>(ch);
        }
    }
    return out.str();
}

std::string readFileLimited(const fs::path& path, std::uint64_t limit, std::string& error) {
    std::error_code ec;
    const auto size = fs::file_size(path, ec);
    if (ec || size == 0 || size > limit) {
        error = ec ? ec.message() : "response size is invalid";
        return {};
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        error = "cannot open downloaded response";
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    in.read(text.data(), static_cast<std::streamsize>(text.size()));
    if (!in) {
        error = "cannot read downloaded response";
        return {};
    }
    return text;
}

// Download mirrors ship as package data instead of string literals.  An
// unsigned executable that embeds a list of third-party download proxies and
// then pulls executables through them matches the static profile of a
// downloader trojan closely enough for machine-learning scanners to flag it.
// Entries are validated as safe HTTPS prefixes by the caller.
struct MirrorList {
    // DiceZone's own mirror ("official"): trusted for the manifest, and the
    // last place packages are downloaded from so it does not carry every user.
    std::string official;
    std::vector<std::string> mirrors;
};

MirrorList parseMirrorList(const nlohmann::json& parsed) {
    constexpr std::size_t kMaxMirrors = 16;
    MirrorList list;
    if (!parsed.is_object()) return list;
    if (const auto official = parsed.find("official");
        official != parsed.end() && official->is_string()) {
        list.official = official->get<std::string>();
    }
    const auto entries = parsed.find("mirrors");
    if (entries == parsed.end() || !entries->is_array()) return list;
    for (const auto& entry : *entries) {
        if (!entry.is_string()) continue;
        list.mirrors.push_back(entry.get<std::string>());
        if (list.mirrors.size() >= kMaxMirrors) break;
    }
    return list;
}

MirrorList loadMirrorList() {
    std::ifstream input("update-mirrors.json", std::ios::binary);
    if (!input) return {};
    return parseMirrorList(nlohmann::json::parse(input, nullptr, false));
}

// Files and directories the updater leaves in updates/ and never needs again.
// Packages are named after the version and build time, so a cached package
// only ever serves the release it was downloaded for.
bool isUpdaterScratch(const std::string& name) {
    return name.find(".part-") != std::string::npos ||
        name.find(".old-") != std::string::npos ||
        name.find(".tmp-") != std::string::npos;
}

std::uint64_t pathBytes(const fs::path& path) {
    std::error_code ec;
    if (fs::is_regular_file(fs::symlink_status(path, ec))) {
        const auto size = fs::file_size(path, ec);
        return ec ? 0 : size;
    }
    std::uint64_t total = 0;
    for (fs::recursive_directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entryError;
        if (it->is_regular_file(entryError)) {
            const auto size = it->file_size(entryError);
            if (!entryError) total += size;
        }
    }
    return total;
}

// Removes [path] and adds what it held to [freed]; reports whether it is gone.
bool removeUpdatePath(const fs::path& path, std::uint64_t& freed) {
    const auto bytes = pathBytes(path);
    std::error_code ec;
    fs::remove_all(path, ec);
    if (ec || fs::exists(fs::symlink_status(path, ec))) return false;
    freed += bytes;
    return true;
}

// Keeps the [keep] most recently written of [entries] and removes the rest.
void keepNewest(std::vector<fs::path> entries, std::size_t keep, std::uint64_t& freed,
                std::size_t& removed) {
    std::vector<std::pair<fs::file_time_type, fs::path>> dated;
    for (auto& path : entries) {
        std::error_code ec;
        const auto time = fs::last_write_time(path, ec);
        dated.emplace_back(ec ? fs::file_time_type::min() : time, std::move(path));
    }
    std::sort(dated.begin(), dated.end(), [](const auto& a, const auto& b) {
        return a.first > b.first;
    });
    for (std::size_t i = keep; i < dated.size(); ++i) {
        if (removeUpdatePath(dated[i].second, freed)) ++removed;
    }
}

}  // namespace

bool parseReleaseManifest(const std::string& text, ReleaseManifest& manifest, std::string& error,
                          bool flutterAndroid) {
    try {
        const auto root = nlohmann::json::parse(text);
        if (!root.is_object()) {
            error = "release manifest root is not an object";
            return false;
        }

        ReleaseManifest parsed;
        parsed.schema = root.value("schema", 0);
        parsed.repository = root.value("repository", std::string());
        parsed.tag = root.value("tag", std::string());
        parsed.version = root.value("version", std::string());
        parsed.build = root.value("build", -1);
        parsed.prerelease = root.value("prerelease", false);
        parsed.publishedAt = root.value("published_at", std::string());
        parsed.releaseUrl = root.value("release_url", std::string());
        if (root.contains("release_notes") && root["release_notes"].is_string())
            parsed.releaseNotes = boundedReleaseNotes(root["release_notes"].get<std::string>());

        std::array<int, 3> versionParts{};
        if (parsed.schema != 1 || parsed.repository != kRepository || !safeTag(parsed.tag) ||
            !parseVersion(parsed.version, versionParts) || parsed.build < 0) {
            error = "release manifest metadata is invalid";
            return false;
        }
        const std::string versionTag = "v" + parsed.version;
        const std::string betaTag = versionTag + "-beta." + std::to_string(parsed.build);
        const std::string buildSuffix = "(" + std::to_string(parsed.build) + ")";
        if (parsed.tag != versionTag && parsed.tag != betaTag &&
            parsed.tag != versionTag + "-beta" + buildSuffix &&
            parsed.tag != versionTag + "-pre" + buildSuffix) {
            error = "release manifest tag does not match version and build";
            return false;
        }
        parsed.releaseUrl =
            "https://github.com/DiceZone/Dice-Next/releases/tag/" + parsed.tag;
        if (!root.contains("assets") || !root["assets"].is_array()) {
            error = "release manifest has no assets";
            return false;
        }

        auto assets = root["assets"];
        // Each generation of Android keys stays readable by the cores that
        // use it: *_assets holds arm64 only (older cores accept one entry),
        // *_abi_assets arm64 and amd64 (older cores reject other arches), and
        // *_assets_v3 every ABI. Read the newest key the manifest has.
        const char* androidAllAssets =
            flutterAndroid ? "android_flutter_assets_v3" : "android_assets_v3";
        const char* androidAbiAssets =
            flutterAndroid ? "android_flutter_abi_assets" : "android_abi_assets";
        const char* androidAssets = flutterAndroid ? "android_flutter_assets" : "android_assets";
        std::size_t androidLimit = 8;
        auto mobile = root.find(androidAllAssets);
        if (mobile == root.end()) {
            mobile = root.find(androidAbiAssets);
            androidLimit = 4;
        }
        if (mobile == root.end()) {
            mobile = root.find(androidAssets);
            androidLimit = 1;
        }
        if (mobile != root.end()) {
            const bool valid = mobile->is_array() && mobile->size() <= androidLimit &&
                std::all_of(mobile->begin(), mobile->end(), [](const nlohmann::json& item) {
                    return item.is_object() && item.value("os", std::string()) == "android";
                });
            if (!valid) {
                error = "release manifest contains invalid Android assets";
                return false;
            }
            for (const auto& item : *mobile) assets.push_back(item);
        }
        for (const auto& item : assets) {
            if (!item.is_object()) continue;
            ReleaseAsset asset;
            asset.os = item.value("os", std::string());
            asset.arch = item.value("arch", std::string());
            asset.name = item.value("name", std::string());
            asset.sha256 = lower(item.value("sha256", std::string()));
            asset.size = item.value("size", 0ULL);
            const bool digestOk = asset.sha256.size() == 64 &&
                std::all_of(asset.sha256.begin(), asset.sha256.end(), [](unsigned char ch) {
                    return std::isxdigit(ch) != 0;
                });
            // Unknown future platforms and architectures are ignored, so this
            // core can still read a manifest that adds a package it cannot use.
            if (asset.os != "windows" && asset.os != "linux" && asset.os != "macos" &&
                asset.os != "android")
                continue;
            if (asset.arch != "amd64" && asset.arch != "arm64" && asset.arch != "armv7")
                continue;
            if (!safeFilename(asset.name) || !digestOk || asset.size == 0 ||
                asset.size > kMaximumAssetSize) {
                error = "release manifest contains an invalid asset";
                return false;
            }
            const bool duplicateTarget = std::any_of(
                parsed.assets.begin(), parsed.assets.end(), [&](const ReleaseAsset& existing) {
                    return existing.os == asset.os && existing.arch == asset.arch;
                });
            if (duplicateTarget) {
                error = "release manifest contains duplicate platform assets";
                return false;
            }
            parsed.assets.push_back(std::move(asset));
        }
        if (parsed.assets.empty()) {
            error = "release manifest has no valid assets";
            return false;
        }
        manifest = std::move(parsed);
        return true;
    } catch (const std::exception& ex) {
        error = std::string("cannot parse release manifest: ") + ex.what();
        return false;
    }
}

int compareRelease(const std::string& leftVersion, int leftBuild,
                   const std::string& rightVersion, int rightBuild) {
    std::array<int, 3> left{}, right{};
    if (!parseVersion(leftVersion, left) || !parseVersion(rightVersion, right)) return 0;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i] != right[i]) return left[i] < right[i] ? -1 : 1;
    }
    if (leftBuild == rightBuild) return 0;
    return leftBuild < rightBuild ? -1 : 1;
}

const ReleaseAsset* selectAsset(const ReleaseManifest& manifest,
                                const std::string& os, const std::string& arch) {
    const auto found = std::find_if(manifest.assets.begin(), manifest.assets.end(),
        [&](const ReleaseAsset& asset) { return asset.os == os && asset.arch == arch; });
    return found == manifest.assets.end() ? nullptr : &*found;
}

bool archiveEntrySafe(const std::string& rawEntry) {
    if (rawEntry.empty() || rawEntry.size() > 1024) return false;
    std::string entry = rawEntry;
    if (!entry.empty() && entry.back() == '\r') entry.pop_back();
    std::replace(entry.begin(), entry.end(), '\\', '/');
    if (entry.empty() || entry.front() == '/' || entry.find(':') != std::string::npos) return false;
    std::istringstream parts(entry);
    std::string part;
    while (std::getline(parts, part, '/')) {
        if (part == "..") return false;
    }
    return true;
}

std::vector<std::string> missingWindowsPackageComponents(const fs::path& packageRoot) {
    std::vector<std::string> missing;
    std::error_code ec;
    const auto requireFile = [&](const fs::path& relative) {
        ec.clear();
        if (!fs::is_regular_file(packageRoot / relative, ec))
            missing.push_back(relative.generic_string());
    };
    const auto requireDirectory = [&](const fs::path& relative) {
        ec.clear();
        if (!fs::is_directory(packageRoot / relative, ec))
            missing.push_back(relative.generic_string() + "/");
    };

    requireFile("dice-next.exe");
    requireFile(fs::path("app") / "dice-next-core.exe");
    requireDirectory("i18n");
    requireFile(fs::path("web") / "dist" / "index.html");
    requireFile(fs::path("docs") / "roadmap.md");

    // Packages through build 883 kept dependencies in lib/. New packages put
    // them beside the core executable so Windows can resolve imports before
    // main() starts. Accept both layouts during the transition.
    ec.clear();
    const bool legacyRuntime = fs::is_directory(packageRoot / "lib", ec);
    ec.clear();
    const bool appRuntime =
        fs::is_regular_file(packageRoot / "app" / "msvcp140.dll", ec) &&
        fs::is_regular_file(packageRoot / "app" / "vcruntime140.dll", ec) &&
        fs::is_regular_file(packageRoot / "app" / "vcruntime140_1.dll", ec);
    if (!legacyRuntime && !appRuntime)
        missing.push_back("app/MSVC runtime DLLs (or legacy lib/)");
    return missing;
}

std::string buildMirroredUrl(const std::string& originalUrl, const std::string& mirror) {
    if (mirror.empty()) return originalUrl;
    return mirror.back() == '/' ? mirror + originalUrl : mirror + "/" + originalUrl;
}

std::vector<std::string> githubAssetNameCandidates(const std::string& manifestName) {
    std::vector<std::string> candidates{manifestName};
    std::string normalized = manifestName;
    std::replace(normalized.begin(), normalized.end(), '(', '.');
    std::replace(normalized.begin(), normalized.end(), ')', '.');
    if (normalized != manifestName) candidates.push_back(std::move(normalized));
    return candidates;
}

std::string currentOs() {
#if defined(_WIN32)
    return "windows";
#elif defined(__APPLE__)
    return "macos";
#elif defined(__ANDROID__)
    return "android";
#else
    return "linux";
#endif
}

std::string currentArch() {
#if defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#elif defined(__arm__) || defined(_M_ARM)
    return "armv7";
#else
    return "amd64";
#endif
}

bool looksLikeAndroidApk(const fs::path& path) {
    const std::string name = lower(path.filename().string());
    return name.size() >= 4 && name.compare(name.size() - 4, 4, ".apk") == 0;
}

std::error_code renameUpdateDirectory(const fs::path& from, const fs::path& to,
                                      const std::function<bool()>& cancelled,
                                      std::chrono::milliseconds patience) {
    std::error_code ec;
    fs::rename(from, to, ec);
#if defined(_WIN32)
    const auto started = std::chrono::steady_clock::now();
    while ((ec.value() == ERROR_ACCESS_DENIED || ec.value() == ERROR_SHARING_VIOLATION) &&
           std::chrono::steady_clock::now() - started < patience && !(cancelled && cancelled())) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        fs::rename(from, to, ec);
        if (!ec) {
            DICE_LOG_INFO("更新文件曾被其他程序占用，等待 {} 毫秒后继续。",
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - started).count());
        }
    }
#else
    (void)cancelled;
    (void)patience;
#endif
    return ec;
}

bool prepareApkUpdateStage(const fs::path& archive, const ReleaseManifest& manifest,
                           std::string& error) {
    std::error_code ec;
    if (!fs::is_regular_file(archive, ec) || fs::file_size(archive, ec) == 0) {
        error = "downloaded Android package is missing";
        return false;
    }
    const std::string fileName = archive.filename().string();
    if (!safeFilename(fileName) || !looksLikeAndroidApk(archive)) {
        error = "downloaded Android package has an unsafe name";
        return false;
    }

    const auto sequence = updaterTemporarySuffix();
    const fs::path updates = fs::path("updates");
    const fs::path pendingNew = updates / ("pending-new-" + sequence);
    const fs::path pending = updates / "pending";
    const fs::path pendingOld = updates / ("pending-old-" + sequence);
    fs::remove_all(pendingNew, ec);
    fs::remove_all(pendingOld, ec);
    fs::create_directories(pendingNew, ec);
    if (ec) {
        error = "cannot create staged Android update directory: " + ec.message();
        return false;
    }

    fs::copy_file(archive, pendingNew / fileName, fs::copy_options::overwrite_existing, ec);
    if (ec) {
        error = "cannot stage the Android APK: " + ec.message();
        fs::remove_all(pendingNew, ec);
        return false;
    }

    const std::uint64_t apkSize = [&] {
        std::error_code sizeEc;
        const auto sz = fs::file_size(archive, sizeEc);
        return sizeEc ? std::uint64_t(0) : static_cast<std::uint64_t>(sz);
    }();
    nlohmann::json metadata{
        {"schema", 1},
        {"tag", manifest.tag},
        {"version", manifest.version},
        {"build", manifest.build},
        {"asset_name", fileName},
        {"asset_size", apkSize},
        {"release_notes", releaseNotesPreview(manifest.releaseNotes)},
        {"staged_at", epochSeconds()},
        {"install_plan_enabled", false},
        {"auto_install_authorized", false},
        {"kind", "android-apk"}
    };
    if (!writePendingMetadata(pendingNew / "update.json", metadata, error)) {
        fs::remove_all(pendingNew, ec);
        return false;
    }
    {
        std::ofstream hold(pendingNew / kUpdateHoldFile, std::ios::binary | std::ios::trunc);
        hold << "Android APK installation requires the system package installer.\n";
        hold.close();
        if (!hold) {
            error = "cannot hold staged update for installation";
            fs::remove_all(pendingNew, ec);
            return false;
        }
    }

    bool hadPending = fs::exists(pending, ec);
    if (hadPending) {
        fs::rename(pending, pendingOld, ec);
        if (ec) {
            error = "cannot rotate previous staged update: " + ec.message();
            fs::remove_all(pendingNew, ec);
            return false;
        }
    }
    fs::rename(pendingNew, pending, ec);
    if (ec) {
        std::error_code restoreError;
        if (hadPending) fs::rename(pendingOld, pending, restoreError);
        fs::remove_all(pendingNew, restoreError);
        error = "cannot activate staged update: " + ec.message();
        return false;
    }
    fs::remove_all(pendingOld, ec);
    return true;
}

ContainerEnvironment detectContainerEnvironment(const ContainerDetectionInput& input) {
    const auto makeResult = [](std::string type, std::string evidence) {
        return ContainerEnvironment{true, std::move(type), std::move(evidence)};
    };
    const auto normalizedMarker = [](std::string value) {
        const auto first = value.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) return std::string();
        const auto last = value.find_last_not_of(" \t\r\n");
        value = lower(value.substr(first, last - first + 1));
        if (value == "0" || value == "false" || value == "no" || value == "off" ||
            value == "host" || value == "baremetal") return std::string();
        return value;
    };
    const auto markerType = [&](const std::string& marker) {
        const std::string value = normalizedMarker(marker);
        if (value.empty()) return std::string();
        if (value.find("kube") != std::string::npos) return std::string("kubernetes");
        if (value.find("podman") != std::string::npos || value.find("libpod") != std::string::npos)
            return std::string("podman");
        if (value.find("docker") != std::string::npos) return std::string("docker");
        if (value.find("containerd") != std::string::npos) return std::string("containerd");
        if (value.find("lxc") != std::string::npos) return std::string("lxc");
        return std::string("container");
    };
    const auto contentType = [](const std::string& content) {
        const std::string value = lower(content);
        static const std::regex dockerCgroup(
            R"((/docker/[0-9a-f]{12,64}($|\n))|((^|/)docker-[0-9a-f]{12,64}\.scope($|\n)))");
        static const std::regex podmanCgroup(
            R"((^|/)libpod-[0-9a-f]{12,64}\.scope($|\n))");
        static const std::regex containerdCgroup(
            R"((^|/)(cri-)?containerd-[0-9a-f]{12,64}\.scope($|\n))");
        if (value.find("kubepods") != std::string::npos ||
            value.find("kubernetes") != std::string::npos) return std::string("kubernetes");
        if (std::regex_search(value, podmanCgroup)) return std::string("podman");
        if (std::regex_search(value, dockerCgroup)) return std::string("docker");
        if (std::regex_search(value, containerdCgroup)) return std::string("containerd");
        if (value.find("lxc.payload") != std::string::npos ||
            value.find("/lxc/") != std::string::npos) return std::string("lxc");
        if (value.find("/garden/") != std::string::npos) return std::string("garden");
        return std::string();
    };
    const auto mountType = [](const std::string& content) {
        // A host mount namespace can see mounts belonging to unrelated Docker
        // containers. Only the entry mounted as this process's root is evidence
        // about this process itself.
        std::istringstream lines(content);
        std::string line;
        while (std::getline(lines, line)) {
            std::istringstream fields(line);
            std::string id, parent, device, root, mountPoint;
            if (!(fields >> id >> parent >> device >> root >> mountPoint) || mountPoint != "/")
                continue;
            const std::string value = lower(line);
            if (value.find("kubepods") != std::string::npos ||
                value.find("/kubernetes/") != std::string::npos)
                return std::string("kubernetes");
            if (value.find("containers/storage") != std::string::npos ||
                value.find("libpod") != std::string::npos)
                return std::string("podman");
            if (value.find("/var/lib/docker/") != std::string::npos ||
                value.find("/docker/containers/") != std::string::npos)
                return std::string("docker");
            if (value.find("/var/lib/containerd/") != std::string::npos ||
                value.find("io.containerd.runtime") != std::string::npos)
                return std::string("containerd");
            if (value.find("lxcfs") != std::string::npos) return std::string("lxc");
        }
        return std::string();
    };

    if (!normalizedMarker(input.kubernetesServiceHost).empty())
        return makeResult("kubernetes", "KUBERNETES_SERVICE_HOST");
    if (const auto type = markerType(input.diceNextMarker); !type.empty())
        return makeResult(type, "DICENEXT_CONTAINER");
    if (!normalizedMarker(input.windowsSandboxMount).empty())
        return makeResult("windows-container", "CONTAINER_SANDBOX_MOUNT_POINT");
    if (const auto type = markerType(input.dotnetMarker); !type.empty())
        return makeResult(type, "DOTNET_RUNNING_IN_CONTAINER");
    if (const auto type = markerType(input.standardMarker); !type.empty())
        return makeResult(type, "container");
    if (const auto type = markerType(input.systemdMarker); !type.empty())
        return makeResult(type, "/run/systemd/container");
    if (input.dockerEnvFile) return makeResult("docker", "/.dockerenv");
    if (input.containerEnvFile) return makeResult("podman", "/run/.containerenv");
    if (const auto type = contentType(input.cgroup); !type.empty())
        return makeResult(type, "/proc/*/cgroup");
    if (const auto type = mountType(input.mountInfo); !type.empty())
        return makeResult(type, "/proc/self/mountinfo");
    return {};
}

ContainerEnvironment detectContainerEnvironment() {
#if defined(__ANDROID__)
    // The phone app is not a Docker/K8s container; APK updates are allowed.
    return {};
#else
    ContainerDetectionInput input;
    input.diceNextMarker = environmentValue("DICENEXT_CONTAINER");
    input.standardMarker = environmentValue("container");
    input.kubernetesServiceHost = environmentValue("KUBERNETES_SERVICE_HOST");
    input.windowsSandboxMount = environmentValue("CONTAINER_SANDBOX_MOUNT_POINT");
    input.dotnetMarker = environmentValue("DOTNET_RUNNING_IN_CONTAINER");
#if defined(__linux__)
    std::error_code ec;
    input.dockerEnvFile = fs::is_regular_file("/.dockerenv", ec);
    ec.clear();
    input.containerEnvFile = fs::is_regular_file("/run/.containerenv", ec);
    input.systemdMarker = readRuntimeProbeFile("/run/systemd/container");
    input.cgroup = readRuntimeProbeFile("/proc/1/cgroup") + "\n" +
        readRuntimeProbeFile("/proc/self/cgroup");
    input.mountInfo = readRuntimeProbeFile("/proc/self/mountinfo");
#endif
    return detectContainerEnvironment(input);
#endif
}

UpdateService::UpdateService(ConfigManager& config, std::function<void()> restart,
                             NotifyCallback notify, ContainerEnvironment container,
                             FetchCallback fetch, DownloadPolicy downloadPolicy, Clock clock,
                             RangeFetchCallback rangeFetch)
    : config_(config), restart_(std::move(restart)), notify_(std::move(notify)),
      container_(std::move(container)), fetch_(std::move(fetch)),
      downloadPolicy_(downloadPolicy), clock_(std::move(clock)),
      rangeFetch_(std::move(rangeFetch)) {
    const DownloadPolicy defaults;
    if (downloadPolicy_.idleTimeout.count() <= 0) downloadPolicy_.idleTimeout = defaults.idleTimeout;
    if (downloadPolicy_.attemptTimeout.count() <= 0) downloadPolicy_.attemptTimeout = defaults.attemptTimeout;
    if (downloadPolicy_.pollInterval.count() <= 0) downloadPolicy_.pollInterval = defaults.pollInterval;
    if (container_.detected) {
        DICE_LOG_INFO("Container runtime detected ({} via {}); self-update download and "
                      "installation are disabled",
            container_.type, container_.evidence);
    }
    std::string pendingError;
    if (!reconcilePendingLocked(settings(), pendingError)) {
        phase_ = "error";
        error_ = pendingError;
    }
    worker_ = std::thread([this] { workerLoop(); });
}

UpdateService::~UpdateService() {
    {
        // An atomic flag alone cannot prevent a notification from falling
        // between the worker's predicate check and entry into wait(). Use the
        // waiter's mutex so shutdown and the check-to-sleep transition cannot
        // interleave; join only after releasing it.
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_.store(true, std::memory_order_release);
    }
    wake_.notify_all();
    if (worker_.joinable()) worker_.join();
}

void UpdateService::emitNotification(const std::string& event,
                                     const std::string& message) const {
    if (!notify_) return;
    try {
        notify_(event, message);
    } catch (const std::exception& ex) {
        DICE_LOG_WARN("更新通知「{}」发送失败：{}", event, ex.what());
    } catch (...) {
        DICE_LOG_WARN("更新通知「{}」发送失败，未取得具体原因。", event);
    }
}

void UpdateService::processInstallResult() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (installResultProcessed_) return;
        installResultProcessed_ = true;
    }

    const fs::path resultPath = fs::path("updates") / "last-result.json";
    std::error_code ec;
    if (!fs::is_regular_file(resultPath, ec)) return;

    std::string readError;
    const std::string text = readFileLimited(resultPath, 64 * 1024, readError);
    try {
        if (text.empty()) throw std::runtime_error(
            readError.empty() ? "result file is empty" : readError);
        const auto result = nlohmann::json::parse(text);
        const auto metadata = result.value("metadata", nlohmann::json::object());
        const bool success = result.value("success", false);
        const std::string tag = metadata.value("tag", std::string("unknown"));
        const std::string version = metadata.value("version", std::string());
        const int build = metadata.value("build", -1);
        const bool runningExpectedBuild =
            version == versionString() && build == buildNumber();

        if (success && runningExpectedBuild) {
            emitNotification("update_result",
                "Dice!Next 更新安装成功：" + tag + "\n当前运行版本：" + releaseTag()
                + "\n\n本次更新内容：\n" + releaseNotesPreview(metadata.value("release_notes", std::string()))
                + "\n发布页：https://github.com/DiceZone/Dice-Next/releases/tag/" + tag);
        } else {
            std::string detail = result.value("message", std::string());
            if (success && !runningExpectedBuild) {
                detail = "启动后的版本与目标版本不一致";
            }
            emitNotification("update_error",
                "Dice!Next 更新安装失败：" + tag +
                "\n当前运行版本：" + releaseTag() + "\n失败阶段：安装后结果核对"
                + "\n原因：" + (detail.empty() ? "安装器未提供原因，请查看 updates 中的安装日志。" : detail));
        }
    } catch (const std::exception& ex) {
        emitNotification("update_error",
            "Dice!Next 无法读取更新安装结果：" + std::string(ex.what()));
    }
    fs::remove(resultPath, ec);
}

UpdateService::Settings UpdateService::settings() const {
    Settings result;
    result.autoCheck = config_.get<bool>("update/auto_check", true);
    result.intervalHours = std::clamp(config_.get<int>("update/check_interval_hours", 6), 1, 168);
    result.action = config_.get<std::string>("update/auto_action", "notify");
    result.scheduledInstall = config_.get<bool>("update/scheduled_install", false);
    if (!scheduledInstallSupported()) result.scheduledInstall = false;
    result.installTime = config_.get<std::string>("update/install_time", "04:00");
    if (!validInstallTime(result.installTime)) result.installTime = "04:00";
    result.source = config_.get<std::string>("update/source", "auto");
    result.customMirror = config_.get<std::string>("update/custom_mirror", "");
    if (result.action != "notify" && result.action != "download" && result.action != "install")
        result.action = "notify";
    if (container_.detected && result.action != "notify") result.action = "notify";
#if defined(__ANDROID__)
    if (result.action == "install") result.action = "download";
#endif
    if (result.source != "auto" && result.source != "direct" &&
        result.source != "mirror" && result.source != "custom")
        result.source = "auto";
    return result;
}

std::int64_t UpdateService::now() const { return clock_ ? clock_() : epochSeconds(); }

void UpdateService::clearPendingStateLocked() {
    scheduledInstallAt_ = 0;
    pendingTag_.clear();
    pendingVersion_.clear();
    pendingBuild_ = -1;
    pendingAssetName_.clear();
    pendingAssetSize_ = 0;
    pendingValid_ = false;
}

bool UpdateService::removePendingFilesLocked(std::string& error) {
    const fs::path stage = fs::path("updates") / "pending";
    std::uint64_t freed = 0;
    std::error_code ec;
    if (fs::exists(fs::symlink_status(stage, ec))) {
        if (!removeUpdatePath(stage, freed)) {
            error = "cannot remove staged update directory";
            return false;
        }
    }
    if (!pendingAssetName_.empty() && safeFilename(pendingAssetName_)) {
        const fs::path cached = fs::path("updates") / "downloads" / pendingAssetName_;
        if (fs::is_regular_file(cached, ec)) {
            removeUpdatePath(cached, freed);
        }
    }
    if (freed > 0) {
        DICE_LOG_INFO("已清理待安装更新包，释放 {:.1f} MB。",
            static_cast<double>(freed) / (1024.0 * 1024.0));
    }
    return true;
}

bool UpdateService::reconcilePendingLocked(const Settings& current, std::string& error, bool arm) {
    const fs::path stage = fs::path("updates") / "pending";
    clearPendingStateLocked();
    if (!fs::is_directory(stage)) return true;

    const fs::path metaPath = stage / "update.json";
    std::error_code ec;
    if (!fs::is_regular_file(metaPath, ec) && !pendingUpdateHeld(stage)) {
        // Clean up empty staging directory or stray APK left without metadata.
        bool empty = true;
        for (const auto& entry : fs::directory_iterator(stage, ec)) {
            (void)entry;
            empty = false;
            break;
        }
        if (empty) {
            std::string ignored;
            removePendingFilesLocked(ignored);
            return true;
        }
        if (!arm || current.action != "install" || !current.scheduledInstall || !scheduledInstallSupported()) {
            return true;
        }
    }
    if (!pendingUpdateHeld(stage) && arm && current.action == "install" &&
        current.scheduledInstall && scheduledInstallSupported()) {
        // Explicitly enabling scheduling also holds a package staged by an older core.
        std::ofstream hold(stage / kUpdateHoldFile, std::ios::binary | std::ios::trunc);
        hold << "Scheduled installation requires core authorization.\n";
        hold.close();
        if (!hold) { error = "cannot hold staged update for scheduled installation"; return false; }
    }
    try {
        std::string readError;
        auto metadata = Json::parse(readFileLimited(metaPath, 64 * 1024, readError));
        pendingTag_ = metadata.at("tag").get<std::string>();
        pendingVersion_ = metadata.at("version").get<std::string>();
        pendingBuild_ = metadata.at("build").get<int>();
        pendingAssetName_ = metadata.value("asset_name", std::string());
        pendingAssetSize_ = metadata.value("asset_size", std::uint64_t(0));
        if (pendingAssetName_.empty()) {
            for (const auto& entry : fs::directory_iterator(stage, ec)) {
                if (ec) break;
                if (entry.is_regular_file(ec) && looksLikeAndroidApk(entry.path())) {
                    pendingAssetName_ = entry.path().filename().string();
                    const auto sz = entry.file_size(ec);
                    if (!ec && pendingAssetSize_ == 0) pendingAssetSize_ = sz;
                    break;
                }
            }
        }
        if (pendingAssetName_.empty()) {
            const fs::path downloads = fs::path("updates") / "downloads";
            if (fs::is_directory(downloads, ec)) {
                for (const auto& entry : fs::directory_iterator(downloads, ec)) {
                    if (ec) break;
                    if (!entry.is_regular_file(ec)) continue;
                    const std::string name = entry.path().filename().string();
                    if (!isUpdaterScratch(name) &&
                        !pendingTag_.empty() &&
                        name.find(pendingTag_) != std::string::npos) {
                        pendingAssetName_ = name;
                        const auto sz = entry.file_size(ec);
                        if (!ec && pendingAssetSize_ == 0) pendingAssetSize_ = sz;
                        break;
                    }
                }
            }
        }
        if (pendingAssetSize_ == 0) {
            pendingAssetSize_ = pathBytes(stage);
        }

        if (compareRelease(versionString(), buildNumber(), pendingVersion_, pendingBuild_) >= 0) {
            // The staged package is already installed or older than the running build:
            // automatically clean it up so it does not linger or offer re-installation.
            std::string ignored;
            removePendingFilesLocked(ignored);
            clearPendingStateLocked();
            if (phase_ == "staged" || phase_ == "scheduled") {
                phase_ = updateAvailable_ ? "available" : (hasLatest_ ? "up_to_date" : "idle");
            }
            return true;
        }
        pendingValid_ = true;
        if (!pendingUpdateHeld(stage)) {
            return true;
        }
        const int timezone = utils::effectiveTimezoneOffsetMinutes();
        const bool previouslyArmed = metadata.value("install_plan_enabled", false);
        const bool previouslyAutoArmed = metadata.value("auto_install_authorized", previouslyArmed);
#if defined(__ANDROID__)
        const bool autoArmed = false;
        const bool enabled = false;
#else
        const bool autoArmed = current.action == "install" && installSupported() && (arm || previouslyAutoArmed);
        const bool enabled = current.action == "install" && current.scheduledInstall && installSupported() &&
            (arm || previouslyArmed);
#endif
        const fs::path restartPermission = stage / kUpdateInstallOnRestartFile;
        if (!autoArmed) {
            fs::remove(restartPermission, ec);
            if (ec) { error = "cannot revoke automatic installation on restart: " + ec.message(); return false; }
        }
        const auto previous = metadata.value("install_at", std::int64_t(0));
        auto due = enabled ? previous : 0;
        if (enabled && (due <= 0 || metadata.value("install_time", std::string()) != current.installTime ||
                       metadata.value("install_timezone", 9999) != timezone)) {
            due = nextInstallTime(now(), timezone, current.installTime);
        }
        if (autoArmed != previouslyAutoArmed || enabled != previouslyArmed || due != previous ||
            (enabled && metadata.value("install_time", std::string()) != current.installTime)) {
            metadata["auto_install_authorized"] = autoArmed;
            metadata["install_plan_enabled"] = enabled;
            metadata["install_at"] = due;
            metadata["install_time"] = current.installTime;
            metadata["install_timezone"] = timezone;
            if (!writePendingMetadata(metaPath, metadata, error)) return false;
        }
        if (autoArmed && !fs::is_regular_file(restartPermission)) {
            std::ofstream permission(restartPermission, std::ios::binary | std::ios::trunc);
            permission << "Automatic installation enabled; apply this verified package on the next start.\n";
            permission.close();
            if (!permission) { error = "cannot authorize automatic installation on restart"; return false; }
        }
        scheduledInstallAt_ = due;
        phase_ = due > 0 ? "scheduled" : "staged";
        return true;
    } catch (const std::exception& ex) {
        error = "cannot restore staged update: " + std::string(ex.what());
        return false;
    }
}

bool UpdateService::downloadSupported() const {
    return !container_.detected;
}

bool UpdateService::installSupported() const {
    if (!downloadSupported()) return false;
#if defined(__ANDROID__)
    return true;
#elif defined(_WIN32)
    wchar_t managed[8]{};
    const DWORD length = GetEnvironmentVariableW(
        L"DICENEXT_MANAGED", managed, static_cast<DWORD>(std::size(managed)));
    std::error_code ec;
    return length > 0 && std::wstring_view(managed) == L"1" &&
        fs::is_regular_file("dice-next.exe", ec) &&
        fs::is_regular_file(fs::path("app") / "dice-next-core.exe", ec);
#else
    return posix::managedLaunch(fs::current_path()) && ::access(".", W_OK) == 0;
#endif
}

bool UpdateService::scheduledInstallSupported() const {
#if defined(__ANDROID__)
    return false;
#else
    return installSupported();
#endif
}

std::string UpdateService::containerUpdateError() const {
    return "self-update download and installation are disabled inside containers; "
        "pull a new image and recreate the container";
}

std::string UpdateService::sourceLabel(const std::string& prefix) {
    if (prefix.empty()) return "GitHub";
    const std::size_t start = prefix.find("://");
    const std::size_t hostStart = start == std::string::npos ? 0 : start + 3;
    const std::size_t hostEnd = prefix.find('/', hostStart);
    return prefix.substr(hostStart, hostEnd == std::string::npos ? std::string::npos : hostEnd - hostStart);
}

UpdateService::Json UpdateService::status() const {
    const Settings current = settings();
    std::lock_guard<std::mutex> lock(mutex_);

    Json latest = nullptr;
    if (hasLatest_) {
        latest = Json{
            {"tag", latest_.tag},
            {"version", latest_.version},
            {"build", latest_.build},
            {"prerelease", latest_.prerelease},
            {"publishedAt", latest_.publishedAt},
            {"releaseUrl", latest_.releaseUrl.empty()
                ? "https://github.com/DiceZone/Dice-Next/releases/tag/" + latest_.tag
                : latest_.releaseUrl}
        };
        if (const auto* asset = selectAsset(latest_, currentOs(), currentArch())) {
            latest["asset"] = Json{
                {"name", asset->name},
                {"size", asset->size},
                {"sha256", asset->sha256}
            };
        }
    }

    const bool pendingExists = pendingValid_ && fs::is_directory(fs::path("updates") / "pending");
    const bool pendingMatchesLatest = pendingExists && (
        !hasLatest_ ||
        pendingTag_ == latest_.tag ||
        (pendingBuild_ >= 0 && !pendingVersion_.empty() &&
         compareRelease(pendingVersion_, pendingBuild_, latest_.version, latest_.build) >= 0)
    );

    return Json{
        {"current", Json{
            {"version", versionString()},
            {"build", buildNumber()},
            {"prerelease", isPrerelease()},
            {"tag", releaseTag()}
        }},
        {"platform", Json{{"os", currentOs()}, {"arch", currentArch()}}},
        {"latest", latest},
        {"updateAvailable", updateAvailable_},
        {"phase", phase_},
        {"cancelSupported", true},
        {"canCancel", downloadActive_ && !downloadCancelled_.load(std::memory_order_acquire)},
        {"error", error_},
        {"source", activeSource_},
        {"downloadedBytes", downloadedBytes_},
        {"totalBytes", totalBytes_},
        {"checkedAt", checkedAt_},
        {"downloadSupported", downloadSupported()},
        {"installSupported", installSupported()},
        {"scheduledInstallSupported", scheduledInstallSupported()},
        {"scheduledInstallAt", scheduledInstallAt_},
        {"pendingTag", pendingExists ? pendingTag_ : ""},
        {"pendingAssetName", pendingExists ? pendingAssetName_ : ""},
        {"pendingAssetSize", pendingExists ? pendingAssetSize_ : std::uint64_t(0)},
        {"pendingMatchesLatest", pendingMatchesLatest},
        {"timezoneMinutes", utils::effectiveTimezoneOffsetMinutes()},
        {"selfUpdateBlockedReason", container_.detected ? "container" : ""},
        {"runtime", Json{
            {"container", container_.detected},
            {"containerType", container_.type},
            {"containerDetection", container_.evidence}
        }},
        {"pending", pendingExists},
        {"settings", Json{
            {"autoCheck", current.autoCheck},
            {"intervalHours", current.intervalHours},
            {"autoAction", current.action},
            {"scheduledInstall", current.scheduledInstall},
            {"installTime", current.installTime},
            {"source", current.source},
            {"customMirror", current.customMirror}
        }}
    };
}

bool UpdateService::updateSettings(const Json& values, std::string& error) {
    try {
        if (!values.is_object()) {
            error = "settings must be an object";
            return false;
        }

        const Settings previous = settings();
        Settings next = previous;
        if (values.contains("scheduledInstall")) {
            if (!values["scheduledInstall"].is_boolean()) {
                error = "scheduledInstall must be a boolean";
                return false;
            }
            next.scheduledInstall = values["scheduledInstall"].get<bool>();
            if (next.scheduledInstall && !scheduledInstallSupported()) {
                error = "scheduled installation requires the Dice!Next package manager (dice-next.exe or start.sh)";
                return false;
            }
        }
        if (values.contains("installTime")) {
            if (!values["installTime"].is_string() ||
                !validInstallTime(values["installTime"].get<std::string>())) {
                error = "installTime must use HH:MM (00:00-23:59)";
                return false;
            }
            next.installTime = values["installTime"].get<std::string>();
        }
        if (values.contains("autoCheck")) {
            if (!values["autoCheck"].is_boolean()) {
                error = "autoCheck must be a boolean";
                return false;
            }
            next.autoCheck = values["autoCheck"].get<bool>();
        }
        if (values.contains("intervalHours")) {
            if (!values["intervalHours"].is_number_integer()) {
                error = "intervalHours must be an integer";
                return false;
            }
            next.intervalHours = values["intervalHours"].get<int>();
            if (next.intervalHours < 1 || next.intervalHours > 168) {
                error = "intervalHours must be between 1 and 168";
                return false;
            }
        }
        if (values.contains("autoAction")) {
            if (!values["autoAction"].is_string()) {
                error = "autoAction must be a string";
                return false;
            }
            next.action = values["autoAction"].get<std::string>();
            if (next.action != "notify" && next.action != "download" && next.action != "install") {
                error = "unknown autoAction";
                return false;
            }
            if (next.action != "notify" && !downloadSupported()) {
                error = containerUpdateError();
                return false;
            }
            if (next.action == "install" && !installSupported()) {
                error = "automatic installation requires the Dice!Next package manager (dice-next.exe or start.sh)";
                return false;
            }
#if defined(__ANDROID__)
            if (next.action == "install") next.action = "download";
#endif
        }
        if (values.contains("source")) {
            if (!values["source"].is_string()) {
                error = "source must be a string";
                return false;
            }
            next.source = values["source"].get<std::string>();
            if (next.source != "auto" && next.source != "direct" &&
                next.source != "mirror" && next.source != "custom") {
                error = "unknown update source";
                return false;
            }
        }
        if (values.contains("customMirror")) {
            if (!values["customMirror"].is_string()) {
                error = "customMirror must be a string";
                return false;
            }
            next.customMirror = values["customMirror"].get<std::string>();
            while (!next.customMirror.empty() && next.customMirror.back() == '/') {
                next.customMirror.pop_back();
            }
            if (!next.customMirror.empty() && !safeHttpsUrl(next.customMirror)) {
                error = "custom mirror must be a safe HTTPS URL";
                return false;
            }
        }
        if (next.source == "custom" && next.customMirror.empty()) {
            error = "custom source requires customMirror";
            return false;
        }

        const auto store = [this](const Settings& value) {
            config_.set<bool>("update/auto_check", value.autoCheck);
            config_.set<int>("update/check_interval_hours", value.intervalHours);
            config_.set<std::string>("update/auto_action", value.action);
            config_.set<bool>("update/scheduled_install", value.scheduledInstall);
            config_.set<std::string>("update/install_time", value.installTime);
            config_.set<std::string>("update/source", value.source);
            config_.set<std::string>("update/custom_mirror", value.customMirror);
        };
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_ == "installing") {
            error = "cannot change update settings while installation is starting";
            return false;
        }
        store(next);
        if (!config_.save()) {
            store(previous);
            error = "cannot save update settings";
            return false;
        }
        if (next.source != previous.source || next.customMirror != previous.customMirror) {
            sourceOrder_.clear();
            sourceCacheUntil_ = 0;
        }
        const bool arm = next.scheduledInstall != previous.scheduledInstall ||
            next.installTime != previous.installTime || next.action != previous.action;
        if (!isBusyLocked()) {
            std::string pendingError;
            if (!reconcilePendingLocked(next, pendingError, arm)) {
                phase_ = "error";
                error_ = pendingError;
                if (arm && next.action == "install") {
                    error = pendingError;
                    return false;
                }
            }
        }
        return true;
    } catch (const std::exception& ex) {
        error = ex.what();
        return false;
    }
}
bool UpdateService::isBusyLocked() const {
    return downloadActive_ || phase_ == "checking" || phase_ == "installing" ||
        job_ != Job::none;
}

bool UpdateService::queueJobLocked(Job job, const std::string& phase, std::string& error) {
    if (stopping_.load(std::memory_order_acquire)) {
        error = "update service is stopping";
        return false;
    }
    if (isBusyLocked()) {
        error = "another update operation is already running";
        return false;
    }
    job_ = job;
    phase_ = phase;
    error_.clear();
    wake_.notify_all();
    return true;
}

bool UpdateService::requestCheck(bool force, std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!queueJobLocked(Job::check, "checking", error)) return false;
    forceCheck_ = force;
    return true;
}

bool UpdateService::requestDownload(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!downloadSupported()) {
        error = containerUpdateError();
        return false;
    }
    if (!hasLatest_ || !updateAvailable_) {
        error = "no newer release is available";
        return false;
    }
    if (!queueJobLocked(Job::download, "connecting", error)) return false;
    downloadedBytes_ = 0;
    totalBytes_ = 0;
    downloadCancelled_.store(false, std::memory_order_release);
    downloadActive_ = true;
    automaticDownload_ = false;
    return true;
}

bool UpdateService::requestCancelDownload(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!downloadActive_) {
        error = "no cancellable download is running";
        return false;
    }
    downloadCancelled_.store(true, std::memory_order_release);
    phase_ = "cancelling";
    return true;
}

bool UpdateService::requestInstall(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!downloadSupported()) {
        error = containerUpdateError();
        return false;
    }
    if (!installSupported()) {
        error = "automatic installation requires the Dice!Next package manager (dice-next.exe or start.sh)";
        return false;
    }
    if (!pendingValid_ || !fs::is_directory(fs::path("updates") / "pending")) {
        error = "no staged update is ready";
        return false;
    }
    if (pendingBuild_ >= 0 && !pendingVersion_.empty() &&
        compareRelease(versionString(), buildNumber(), pendingVersion_, pendingBuild_) >= 0) {
        std::string ignored;
        removePendingFilesLocked(ignored);
        clearPendingStateLocked();
        error = "staged update is already installed or outdated";
        return false;
    }
    if (hasLatest_ && updateAvailable_ &&
        pendingTag_ != latest_.tag &&
        (pendingBuild_ < 0 || pendingVersion_.empty() ||
         compareRelease(pendingVersion_, pendingBuild_, latest_.version, latest_.build) < 0)) {
        error = "staged update (" + pendingTag_ + ") is older than the latest release (" +
            latest_.tag + "); please download the latest package first";
        return false;
    }
    if (!queueJobLocked(Job::install, "installing", error)) return false;
    scheduledInstallJob_ = false;
    return true;
}

bool UpdateService::clearPending(std::string& error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (isBusyLocked()) {
        error = "cannot delete staged update while an update operation is running";
        return false;
    }
    if (!removePendingFilesLocked(error)) return false;
    clearPendingStateLocked();
    error_.clear();
    phase_ = updateAvailable_ ? "available" : (hasLatest_ ? "up_to_date" : "idle");
    return true;
}

bool UpdateService::requestManualRestart(std::string& error) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (phase_ == "installing") {
            error = "installation and restart are already starting";
            return false;
        }
        // The explicit endpoint coordinates a ready package with the worker.
        // Other starts use the persisted launcher permission for the same policy.
#if !defined(__ANDROID__)
        if (!isBusyLocked() && settings().action == "install" && installSupported() &&
            fs::is_directory(fs::path("updates") / "pending")) {
            if (!queueJobLocked(Job::install, "installing", error)) return false;
            scheduledInstallJob_ = false;
            return true;
        }
#endif
    }
    if (!restart_) { error = "restart callback is not available"; return false; }
    try { restart_(); return true; }
    catch (const std::exception& ex) { error = ex.what(); return false; }
    catch (...) { error = "restart callback failed"; return false; }
}

void UpdateService::tick() {
    processInstallResult();

    bool due = false;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (isBusyLocked()) return;
        const Settings current = settings();
        std::string pendingError;
        if (!reconcilePendingLocked(current, pendingError)) {
            phase_ = "error";
            error_ = pendingError;
            return;
        }
        if (scheduledInstallAt_ > 0 && now() >= scheduledInstallAt_) {
            std::string ignored;
            if (queueJobLocked(Job::install, "installing", ignored)) scheduledInstallJob_ = true;
            return;
        }
        if (!current.autoCheck) return;
        const auto interval = static_cast<std::int64_t>(current.intervalHours) * 60 * 60;
        due = checkedAt_ == 0 || epochSeconds() - checkedAt_ >= interval;
    }
    if (due) {
        std::string ignored;
        requestCheck(false, ignored);
    }
}

void UpdateService::cleanupUpdateFiles() {
    const fs::path updates("updates");
    std::error_code ec;
    if (!fs::is_directory(updates, ec)) return;
    std::uint64_t freed = 0;
    std::size_t removed = 0;
    std::vector<fs::path> failed;
    for (const auto& entry : fs::directory_iterator(updates, ec)) {
        const std::string name = entry.path().filename().string();
        // Leftovers of a preparation or check that was interrupted; nothing
        // runs before this, so none of them belongs to a live operation.
        if (name == "tmp" || name.rfind("extract-", 0) == 0 ||
            name.rfind("pending-new-", 0) == 0 || name.rfind("pending-old-", 0) == 0 ||
            name == "last-result.tmp") {
            if (removeUpdatePath(entry.path(), freed)) ++removed;
        } else if (name.rfind("failed-", 0) == 0) {
            failed.push_back(entry.path());
        }
    }
    // A failed package is kept for inspection; only the latest one matters.
    keepNewest(std::move(failed), 1, freed, removed);

    // Each installation moves the whole previous program here. Keep the latest
    // for manual recovery; while an interrupted transaction is on record the
    // launcher still needs its backup, so leave them all.
    const fs::path rollbacks = updates / "rollbacks";
    if (fs::is_directory(rollbacks, ec) && !fs::exists(updates / "transaction.json", ec)) {
        std::vector<fs::path> entries;
        for (const auto& entry : fs::directory_iterator(rollbacks, ec)) entries.push_back(entry.path());
        keepNewest(std::move(entries), 1, freed, removed);
    }

    // Keep the newest package: it may be staged, scheduled or waiting for a
    // manual installation. Older ones belong to releases already passed.
    const fs::path downloads = updates / "downloads";
    if (fs::is_directory(downloads, ec)) {
        std::vector<fs::path> archives;
        for (const auto& entry : fs::directory_iterator(downloads, ec)) {
            if (isUpdaterScratch(entry.path().filename().string())) {
                if (removeUpdatePath(entry.path(), freed)) ++removed;
            } else {
                archives.push_back(entry.path());
            }
        }
        keepNewest(std::move(archives), 1, freed, removed);
    }

    if (removed > 0) {
        DICE_LOG_INFO("已清理 updates 中 {} 项旧的更新文件，释放 {:.1f} MB。",
            removed, static_cast<double>(freed) / (1024.0 * 1024.0));
    }
}

void UpdateService::workerLoop() {
    try {
        cleanupUpdateFiles();
    } catch (const std::exception& ex) {
        DICE_LOG_WARN("清理旧的更新文件失败：{}", ex.what());
    }
    while (true) {
        Job next = Job::none;
        bool force = false;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            wake_.wait(lock, [&] {
                return stopping_.load(std::memory_order_acquire) || job_ != Job::none;
            });
            if (stopping_.load(std::memory_order_acquire)) break;
            next = job_;
            job_ = Job::none;
            force = forceCheck_;
            forceCheck_ = false;
        }

        try {
            if (next == Job::check) doCheck(force);
            else if (next == Job::download) doDownload();
            else if (next == Job::install) doInstall();
        } catch (const std::exception& ex) {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_.load(std::memory_order_acquire)) break;
            const bool cancelled = downloadActive_ && downloadCancelled_.load(std::memory_order_acquire);
            downloadActive_ = false;
            automaticDownload_ = false;
            phase_ = cancelled ? "cancelled" : "error";
            error_ = cancelled ? "" : ex.what();
            DICE_LOG_ERROR("自动更新任务异常：{}；本次更新未完成。", ex.what());
        }
    }
}

std::vector<UpdateService::Source> UpdateService::configuredSources(
    const Settings& current, const std::vector<std::string>& mirrors) const {
    std::vector<Source> result;
    auto add = [&](std::string prefix, bool trusted, bool official) {
        while (!prefix.empty() && prefix.back() == '/') prefix.pop_back();
        if (!prefix.empty() && !safeHttpsUrl(prefix)) return;
        if (std::none_of(result.begin(), result.end(), [&](const Source& item) {
                return item.prefix == prefix;
            })) {
            Source source{prefix, sourceLabel(prefix), 0};
            if (official && !prefix.empty()) source.label += "（官方镜像）";
            source.trusted = trusted;
            source.official = official && !prefix.empty();
            result.push_back(std::move(source));
        }
    };

    if (current.source == "direct") {
        add("", true, false);
    } else if (current.source == "custom") {
        add(current.customMirror, true, false);
    } else {
        const bool direct = current.source == "auto";
        if (direct) add("", true, false);
        const auto list = loadMirrorList();
        if (!list.official.empty()) add(list.official, true, true);
        // Let GitHub answer first when it can, so the official mirror only
        // serves the manifest to those who cannot reach GitHub.
        if (direct) {
            for (auto& source : result) {
                if (source.official) source.startDelayMs = 2500;
            }
        }
        for (const auto& mirror : mirrors.empty() ? list.mirrors : mirrors) {
            if (!mirror.empty()) add(mirror, false, false);
        }
    }
    return result;
}

bool UpdateService::fetchToFile(const std::string& url, const fs::path& output,
                                std::uint64_t maxBytes, int timeoutSeconds,
                                std::string& error,
                                const CancellationCheck& cancelled) {
    if (!safeHttpsUrl(url) || maxBytes == 0 || maxBytes > kMaximumAssetSize + 1024) {
        error = "unsafe or invalid download request";
        return false;
    }

    std::error_code ec;
    fs::create_directories(output.parent_path(), ec);
    if (ec) {
        error = ec.message();
        return false;
    }
    fs::remove(output, ec);
    ec.clear();

    if (cancelled && cancelled()) {
        error = "update operation cancelled";
        return false;
    }

    dice::http::Fetch req;
    req.url = url;
    req.output = output;
    req.maxBytes = maxBytes;
    req.connectTimeoutSec = 5;
    req.timeoutSec = (std::max)(timeoutSeconds, 6);
    req.userAgent = "DiceNext-Updater/3";
    req.headers.emplace_back("Accept", "application/octet-stream");
    req.cancelled = cancelled;
    const auto probe = dice::http::fetch(req);
    if (probe.cancelled) {
        fs::remove(output, ec);
        error = "update operation cancelled";
        return false;
    }
    if (!probe.ok() || !fs::is_regular_file(output, ec)) {
        fs::remove(output, ec);
        error = "download failed";
        if (probe.http > 0) error += " (HTTP " + std::to_string(probe.http) + ")";
        else if (!probe.error.empty()) error += " (" + probe.error + ")";
        return false;
    }
    const auto size = fs::file_size(output, ec);
    if (ec || size == 0 || size > maxBytes) {
        fs::remove(output, ec);
        error = "downloaded file size is invalid";
        return false;
    }
    return true;
}

bool UpdateService::fetchRangeToFile(const std::string& url, const fs::path& output,
                                     std::uint64_t first, std::uint64_t last,
                                     int timeoutSeconds, std::string& error,
                                     const CancellationCheck& cancelled) {
    if (!safeHttpsUrl(url) || last < first || last >= kMaximumAssetSize) {
        error = "unsafe or invalid download request";
        return false;
    }
    const std::uint64_t length = last - first + 1;
    dice::http::Fetch req;
    req.url = url;
    req.output = output;
    req.maxBytes = length;
    req.range = std::to_string(first) + "-" + std::to_string(last);
    req.connectTimeoutSec = 5;
    req.timeoutSec = (std::max)(timeoutSeconds, 6);
    req.userAgent = "DiceNext-Updater/3";
    req.headers.emplace_back("Accept", "application/octet-stream");
    req.cancelled = cancelled;
    const auto result = dice::http::fetch(req);
    std::error_code ec;
    if (result.cancelled) {
        fs::remove(output, ec);
        error = "update operation cancelled";
        return false;
    }
    if (!result.ok() || !fs::is_regular_file(output, ec) ||
        fs::file_size(output, ec) != length || ec) {
        fs::remove(output, ec);
        error = "download failed";
        if (!result.error.empty()) error += " (" + result.error + ")";
        else if (result.http > 0) error += " (HTTP " + std::to_string(result.http) + ")";
        return false;
    }
    return true;
}

bool UpdateService::fetchSegmented(const std::string& url, const fs::path& output,
                                   std::uint64_t size, int timeoutSeconds, std::string& error,
                                   const CancellationCheck& cancelled,
                                   const std::function<void(std::uint64_t)>& progress) {
    const auto segments = static_cast<std::uint64_t>(
        (std::clamp)(downloadPolicy_.officialSegments, 1, 16));
    const std::uint64_t chunk = (size + segments - 1) / segments;
    struct Piece {
        std::uint64_t first = 0;
        std::uint64_t last = 0;
        fs::path file;
        std::string error;
        bool ok = false;
    };
    std::vector<Piece> pieces;
    for (std::uint64_t first = 0; first < size; first += chunk) {
        Piece piece;
        piece.first = first;
        piece.last = (std::min)(first + chunk, size) - 1;
        piece.file = output;
        piece.file += ".seg" + std::to_string(pieces.size());
        pieces.push_back(std::move(piece));
    }

    std::atomic<bool> failed{false};
    std::atomic<std::size_t> finished{0};
    std::mutex errorMutex;
    std::string firstError;
    const auto stop = [&] {
        return failed.load(std::memory_order_acquire) || (cancelled && cancelled());
    };
    const auto removePieces = [&] {
        std::error_code ignored;
        for (const auto& piece : pieces) fs::remove(piece.file, ignored);
    };
    const auto fetchPiece = [&](Piece& piece) {
        const int attempts = (std::max)(downloadPolicy_.segmentAttempts, 1);
        for (int attempt = 0; attempt < attempts && !stop(); ++attempt) {
            piece.error.clear();
            piece.ok = rangeFetch_
                ? rangeFetch_(url, piece.file, piece.first, piece.last, timeoutSeconds,
                              piece.error, stop)
                : fetchRangeToFile(url, piece.file, piece.first, piece.last, timeoutSeconds,
                                   piece.error, stop);
            std::error_code ec;
            if (piece.ok && fs::file_size(piece.file, ec) == piece.last - piece.first + 1 && !ec) {
                finished.fetch_add(1, std::memory_order_acq_rel);
                return;
            }
            piece.ok = false;
            fs::remove(piece.file, ec);
            // A server without range support fails every piece the same way.
            if (piece.error.find("byte range") != std::string::npos) break;
        }
        {
            // Pieces stopped because another failed report "cancelled"; keep
            // the error of the one that actually failed.
            std::lock_guard<std::mutex> lock(errorMutex);
            if (firstError.empty() && !failed.load(std::memory_order_acquire))
                firstError = piece.error.empty() ? "segmented download failed" : piece.error;
        }
        failed.store(true, std::memory_order_release);
        finished.fetch_add(1, std::memory_order_acq_rel);
    };

    std::vector<std::thread> workers;
    workers.reserve(pieces.size());
    try {
        for (auto& piece : pieces) workers.emplace_back([&fetchPiece, &piece] { fetchPiece(piece); });
    } catch (...) {
        failed.store(true, std::memory_order_release);
        for (auto& worker : workers) if (worker.joinable()) worker.join();
        removePieces();
        throw;
    }

    // Report progress from here; each worker only touches its own piece.
    while (finished.load(std::memory_order_acquire) < pieces.size()) {
        std::uint64_t received = 0;
        for (const auto& piece : pieces) {
            std::error_code ec;
            const auto current = fs::file_size(piece.file, ec);
            if (!ec) received += current;
        }
        if (progress) progress((std::min)(received, size));
        std::this_thread::sleep_for(downloadPolicy_.pollInterval);
    }
    for (auto& worker : workers) worker.join();

    if (cancelled && cancelled()) {
        removePieces();
        error = "update operation cancelled";
        return false;
    }
    if (failed.load(std::memory_order_acquire)) {
        error = firstError.empty() ? "segmented download failed" : firstError;
        removePieces();
        return false;
    }

    std::ofstream joined(output, std::ios::binary | std::ios::trunc);
    for (const auto& piece : pieces) {
        std::ifstream part(piece.file, std::ios::binary);
        joined << part.rdbuf();
        if (!part || !joined) break;
    }
    joined.close();
    removePieces();
    std::error_code ec;
    if (!joined || fs::file_size(output, ec) != size || ec) {
        fs::remove(output, ec);
        error = "cannot assemble downloaded segments";
        return false;
    }
    return true;
}

std::string UpdateService::fetchText(const std::string& url, std::uint64_t maxBytes,
                                     int timeoutSeconds, std::string& error,
                                     const CancellationCheck& cancelled) const {
    fs::path temporaryRoot = fs::path("updates") / "tmp";
    if (container_.detected) {
        std::error_code ec;
        const fs::path systemTemporary = fs::temp_directory_path(ec);
        if (!ec) temporaryRoot = systemTemporary / "dice-next-updater";
    }
    const fs::path temporary = temporaryRoot /
        ("manifest-" + updaterTemporarySuffix() + ".json");

    const auto shouldCancel = [this, &cancelled] {
        return stopping_.load(std::memory_order_acquire) ||
            (cancelled && cancelled());
    };

    const bool fetched = fetch_
        ? fetch_(url, temporary, maxBytes, timeoutSeconds, error, shouldCancel)
        : fetchToFile(url, temporary, maxBytes, timeoutSeconds, error, shouldCancel);
    std::string body;
    if (fetched) body = readFileLimited(temporary, maxBytes, error);
    std::error_code ec;
    fs::remove(temporary, ec);
    return body;
}

std::vector<std::string> UpdateService::recommendedMirrors() const {
    if (!downloadSupported()) return {};
    const auto sources = configuredSources(settings());
    const auto official = std::find_if(sources.begin(), sources.end(),
        [](const Source& source) { return source.official; });
    if (official == sources.end()) return {};

    std::string error;
    const std::string body = fetchText(official->prefix + "/update-mirrors.json", 64 * 1024, 6,
        error, [this] { return downloadCancelled_.load(std::memory_order_acquire); });
    const auto parsed = nlohmann::json::parse(body, nullptr, false);
    std::vector<std::string> mirrors;
    if (parsed.is_object() && parsed.contains("schema") && parsed["schema"] == 1) {
        mirrors = parseMirrorList(parsed).mirrors;
        std::erase_if(mirrors, [](const std::string& mirror) { return !safeHttpsUrl(mirror); });
    }
    if (mirrors.empty()) {
        DICE_LOG_DEBUG("未能从 {} 读取镜像推荐顺序（{}），改用随程序附带的镜像清单。",
            official->label, error.empty() ? "内容无效" : error);
    }
    return mirrors;
}

UpdateService::ProbeResult UpdateService::probeManifest(
    const Source& source, const CancellationCheck& cancelled) const {
    ProbeResult result;
    result.source = source;
    result.source.answered = false;
    const auto started = std::chrono::steady_clock::now();
    const std::string body = fetchText(buildMirroredUrl(kLatestManifestUrl, source.prefix),
        kManifestLimit, 12, result.error, cancelled);
    if (body.empty()) return result;

#if defined(__ANDROID__)
    const bool flutterAndroid = environmentValue("DICENEXT_ANDROID_APP_VARIANT") == "flutter";
#else
    const bool flutterAndroid = false;
#endif
    if (!parseReleaseManifest(body, result.manifest, result.error, flutterAndroid)) return result;
    if (flutterAndroid && !selectAsset(result.manifest, "android", currentArch())) {
        result.error = "release manifest has no Flutter Android package";
        return result;
    }
    result.source.latencyMs = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - started).count();
    result.source.answered = true;
    result.ok = true;
    return result;
}

std::vector<UpdateService::ProbeResult> UpdateService::raceManifestSources(
    const std::vector<Source>& sources) const {
    struct RaceState {
        std::mutex mutex;
        std::condition_variable wake;
        std::vector<ProbeResult> results;
        std::size_t completed = 0;
        std::size_t trustedPending = 0;
        bool untrustedOk = false;
        bool hasWinner = false;
        std::atomic<bool> cancel{false};
        // Trusted sources that start at once; a delayed one stops waiting
        // as soon as all of these have failed.
        std::atomic<std::size_t> immediateTrustedPending{0};
    } state;

    state.results.reserve(sources.size());
    state.trustedPending = static_cast<std::size_t>(std::count_if(
        sources.begin(), sources.end(), [](const Source& source) { return source.trusted; }));
    state.immediateTrustedPending.store(static_cast<std::size_t>(std::count_if(
        sources.begin(), sources.end(), [](const Source& source) {
            return source.trusted && source.startDelayMs <= 0;
        })));
    // Keep this on std::thread rather than std::jthread: the macOS release
    // runner still targets the Xcode 15.4 libc++ that lacks jthread/stop_token.
    std::vector<std::thread> workers;
    workers.reserve(sources.size());
    try {
        for (const auto& source : sources) {
            workers.emplace_back([this, source, &state] {
                ProbeResult result;
                try {
                    const auto until = std::chrono::steady_clock::now() +
                        std::chrono::milliseconds((std::max)(source.startDelayMs, 0));
                    while (std::chrono::steady_clock::now() < until &&
                           state.immediateTrustedPending.load(std::memory_order_acquire) > 0 &&
                           !state.cancel.load(std::memory_order_acquire) &&
                           !stopping_.load(std::memory_order_acquire)) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(20));
                    }
                    if (state.cancel.load(std::memory_order_acquire)) {
                        result.source = source;
                        result.error = "not needed";
                    } else {
                        result = probeManifest(source, [&state] {
                            return state.cancel.load(std::memory_order_acquire);
                        });
                    }
                } catch (const std::exception& ex) {
                    result.source = source;
                    result.error = ex.what();
                } catch (...) {
                    result.source = source;
                    result.error = "manifest probe failed";
                }

                {
                    std::lock_guard<std::mutex> lock(state.mutex);
                    if (!result.ok && source.trusted && source.startDelayMs <= 0)
                        state.immediateTrustedPending.fetch_sub(1, std::memory_order_acq_rel);
                    if (source.trusted) --state.trustedPending;
                    else if (result.ok) state.untrustedOk = true;
                    // A third-party manifest only counts once every trusted
                    // source has failed: it decides which SHA-256 we accept.
                    if (!state.hasWinner &&
                        ((result.ok && source.trusted) ||
                         (state.trustedPending == 0 && state.untrustedOk))) {
                        state.hasWinner = true;
                        state.cancel.store(true, std::memory_order_release);
                    }
                    state.results.push_back(std::move(result));
                    ++state.completed;
                }
                state.wake.notify_one();
            });
        }
    } catch (...) {
        // A partially constructed vector of joinable std::threads would call
        // std::terminate while unwinding. Cancel and reap those already
        // started before propagating the allocation/thread creation failure.
        state.cancel.store(true, std::memory_order_release);
        for (auto& worker : workers) if (worker.joinable()) worker.join();
        throw;
    }

    {
        std::unique_lock<std::mutex> lock(state.mutex);
        state.wake.wait(lock, [&] {
            return state.hasWinner || state.completed == sources.size() ||
                stopping_.load(std::memory_order_acquire);
        });
        if (state.hasWinner || stopping_.load(std::memory_order_acquire)) {
            state.cancel.store(true, std::memory_order_release);
        }
    }
    for (auto& worker : workers) if (worker.joinable()) worker.join();

    std::vector<ProbeResult> results;
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        results = std::move(state.results);
    }
    std::sort(results.begin(), results.end(), [](const ProbeResult& left, const ProbeResult& right) {
        if (left.ok != right.ok) return left.ok > right.ok;
        return left.source.latencyMs < right.source.latencyMs;
    });
    return results;
}

void UpdateService::doCheck(bool force) {
    const Settings current = settings();
    auto failCheck = [&](const std::string& reason) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if(stopping_.load(std::memory_order_acquire))return;
            phase_="error";error_=reason;checkedAt_=epochSeconds();
        }
        DICE_LOG_WARN("版本检查未完成：{}；继续运行当前版本。",reason);
        emitNotification("update_error","Dice!Next 无法完成更新检查。\n失败阶段：检查新版本\n当前版本：" + releaseTag()
            + "\n运行平台：" + currentOs() + " / " + currentArch() + "\n原因：" + reason
            + "\n未下载或替换程序文件，将继续运行当前版本。");
    };
    ProbeResult selected;
    std::vector<Source> cachedSources;
    std::vector<Source> configured;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!force && sourceCacheUntil_ > epochSeconds()) cachedSources = sourceOrder_;
    }

    if (!cachedSources.empty()) {
        for (const auto& source : cachedSources) {
            if (!source.trusted) continue;
            selected = probeManifest(source);
            if (stopping_.load(std::memory_order_acquire)) return;
            if (selected.ok) break;
        }
    }

    std::vector<ProbeResult> raced;
    if (!selected.ok) {
        configured = configuredSources(current);
        if (configured.empty()) {
            failCheck("未配置有效的 GitHub／镜像更新源，请检查更新源设置。");
            return;
        }
        raced = raceManifestSources(configured);
        if (stopping_.load(std::memory_order_acquire)) return;
        auto found = std::find_if(raced.begin(), raced.end(),
            [](const ProbeResult& result) { return result.ok && result.source.trusted; });
        if (found == raced.end()) {
            found = std::find_if(raced.begin(), raced.end(),
                [](const ProbeResult& result) { return result.ok; });
        }
        if (found != raced.end()) selected = *found;
    }

    if (!selected.ok) {
        std::string details = "GitHub 与已配置的镜像更新源均不可用";
        // List in configured order so GitHub and the official mirror always show.
        size_t count = 0;
        for (const auto& source : configured) {
            const auto result = std::find_if(raced.begin(), raced.end(),
                [&](const ProbeResult& item) { return item.source.prefix == source.prefix; });
            if (result == raced.end() || result->error.empty()) continue;
            details += "\n- " + result->source.label + "：" + result->error;
            if (++count >= 8) break;
        }
        failCheck(details);
        return;
    }
    if (!selected.source.trusted) {
        DICE_LOG_WARN("GitHub 与官方镜像均无法读取更新清单，改用第三方镜像 {} 提供的清单。",
            selected.source.label);
    }

    if (!selectAsset(selected.manifest, currentOs(), currentArch())) {
        failCheck("发布版本 " + selected.manifest.tag + " 没有适用于 " + currentOs() + " / " + currentArch() + " 的程序包。");
        return;
    }

    std::vector<Source> ordered;
    if (!raced.empty()) {
        for (const auto& result : raced) if (result.ok) ordered.push_back(result.source);
        for (const auto& source : configured) {
            if (std::none_of(ordered.begin(), ordered.end(), [&](const Source& item) {
                    return item.prefix == source.prefix;
                })) {
                ordered.push_back(source);
            }
        }
    } else {
        ordered = cachedSources;
        const auto found = std::find_if(ordered.begin(), ordered.end(), [&](const Source& source) {
            return source.prefix == selected.source.prefix;
        });
        if (found != ordered.end()) std::rotate(ordered.begin(), found, found + 1);
    }
    if (ordered.empty()) ordered.push_back(selected.source);
    // The official mirror carries packages only when nothing else can.
    std::stable_partition(ordered.begin(), ordered.end(),
        [](const Source& source) { return !source.official; });

    const bool available = compareRelease(versionString(), buildNumber(),
        selected.manifest.version, selected.manifest.build) < 0;
    const std::string checkedTag = selected.manifest.tag;
    const std::string checkedReleaseUrl = selected.manifest.releaseUrl;
    const std::string checkedReleaseNotes = releaseNotesPreview(selected.manifest.releaseNotes);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopping_.load(std::memory_order_acquire)) return;
        latest_ = std::move(selected.manifest);
        hasLatest_ = true;
        updateAvailable_ = available;
        automaticDownload_ = false;
        activeSource_ = selected.source.label;
        sourceOrder_ = std::move(ordered);
        sourceCacheUntil_ = epochSeconds() + kMirrorCacheSeconds;
        checkedAt_ = epochSeconds();
        error_.clear();
        const Settings activeSettings = settings();
        std::string ignoredPendingErr;
        reconcilePendingLocked(activeSettings, ignoredPendingErr);
        const bool pendingMatches = pendingValid_ && (
            pendingTag_ == latest_.tag ||
            (pendingBuild_ >= 0 && !pendingVersion_.empty() &&
             compareRelease(pendingVersion_, pendingBuild_, latest_.version, latest_.build) >= 0)
        );
        if (!pendingMatches) {
            scheduledInstallAt_ = 0;
        }
        phase_ = pendingMatches
            ? (scheduledInstallAt_ > 0 ? "scheduled" : "staged")
            : (available ? "available" : "up_to_date");
        DICE_LOG_DEBUG("通过 {} 完成版本检查：最新版本 {}，当前版本 {}。",
            activeSource_, latest_.tag, releaseTag());

        if (available && !pendingMatches && activeSettings.action != "notify" && downloadSupported()) {
            downloadedBytes_ = 0;
            totalBytes_ = 0;
            automaticDownload_ = true;
            phase_ = "connecting";
            downloadCancelled_.store(false, std::memory_order_release);
            downloadActive_ = true;
            job_ = Job::download;
            wake_.notify_all();
        }
    }

    if (!stopping_.load(std::memory_order_acquire) && available && notify_ &&
        config_.get<std::string>("update/last_notified_tag", "") != checkedTag) {
        const std::string action = container_.detected
            ? "仅通知（容器内禁止程序自更新，请更新镜像后重建容器）"
            : current.action == "download"
                ? "自动下载" : current.action == "install"
                    ? (current.scheduledInstall ? "自动下载，定时安装（" + current.installTime + "，服务器时区）" : "自动下载并安装")
                    : "仅通知";
        emitNotification("update_available",
            "检测到 Dice!Next 新版本：" + checkedTag +
            "\n当前版本：" + releaseTag() +
            "\n更新策略：" + action +
            "\n检测来源：" + selected.source.label +
            "\n运行平台：" + currentOs() + " / " + currentArch() +
            "\n\n本次更新内容：\n" + checkedReleaseNotes +
            "\n发布页：" + checkedReleaseUrl);
        config_.set<std::string>("update/last_notified_tag", checkedTag);
        if (!config_.save()) {
            DICE_LOG_WARN("更新通知去重标记 {} 未能保存，后续可能重复通知。", checkedTag);
        }
    }
}
bool UpdateService::sha256File(const fs::path& file, std::string& digest, std::string& error,
                               const CancellationCheck& cancelled) {
    std::ifstream input(file, std::ios::binary);
    if (!input) {
        error = "cannot open downloaded asset for hashing";
        return false;
    }

    EVP_MD_CTX* context = EVP_MD_CTX_new();
    if (!context || EVP_DigestInit_ex(context, EVP_sha256(), nullptr) != 1) {
        if (context) EVP_MD_CTX_free(context);
        error = "cannot initialize SHA-256";
        return false;
    }

    std::array<char, 64 * 1024> buffer{};
    while (input) {
        if (cancelled && cancelled()) {
            EVP_MD_CTX_free(context);
            error = "update operation cancelled";
            return false;
        }
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = input.gcount();
        if (count > 0 && EVP_DigestUpdate(context, buffer.data(),
                                           static_cast<std::size_t>(count)) != 1) {
            EVP_MD_CTX_free(context);
            error = "cannot calculate SHA-256";
            return false;
        }
    }
    if (!input.eof()) {
        EVP_MD_CTX_free(context);
        error = "cannot read downloaded asset";
        return false;
    }

    std::array<unsigned char, EVP_MAX_MD_SIZE> bytes{};
    unsigned int length = 0;
    if (EVP_DigestFinal_ex(context, bytes.data(), &length) != 1) {
        EVP_MD_CTX_free(context);
        error = "cannot finalize SHA-256";
        return false;
    }
    EVP_MD_CTX_free(context);

    std::ostringstream output;
    output << std::hex << std::setfill('0');
    for (unsigned int i = 0; i < length; ++i) output << std::setw(2) << static_cast<int>(bytes[i]);
    digest = output.str();
    return true;
}

bool UpdateService::downloadAsset(const ReleaseManifest& manifest, const ReleaseAsset& asset,
                                  const std::vector<Source>& sources, fs::path& archive,
                                  std::string& usedSource, std::string& error) {
    const fs::path downloads = fs::path("updates") / "downloads";
    std::error_code ec;
    fs::create_directories(downloads, ec);
    if (ec) {
        error = ec.message();
        return false;
    }

    archive = downloads / asset.name;
    const auto shouldCancel = [this] {
        return stopping_.load(std::memory_order_acquire) ||
            downloadCancelled_.load(std::memory_order_acquire);
    };
    if (fs::is_regular_file(archive, ec) && fs::file_size(archive, ec) == asset.size) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!shouldCancel()) phase_ = "verifying";
        }
        std::string existingDigest;
        std::string digestError;
        if (sha256File(archive, existingDigest, digestError, shouldCancel) &&
            lower(existingDigest) == asset.sha256) {
            usedSource = "local cache";
            return true;
        }
    }

    const auto downloadNames = githubAssetNameCandidates(asset.name);
    std::string failures;

    for (const auto& source : sources) {
        // The last source is kept however slow it is: nothing is left to switch to.
        const bool hasNextSource = &source != &sources.back();
        for (const auto& downloadName : downloadNames) {
            if (shouldCancel()) {
                error = "update operation cancelled";
                return false;
            }
            const std::string originalUrl =
                "https://github.com/DiceZone/Dice-Next/releases/download/" +
                urlEncodeSegment(manifest.tag) + "/" + urlEncodeSegment(downloadName);
            const fs::path partial = downloads /
                (asset.name + ".part-" + updaterTemporarySuffix());
            const std::string url = buildMirroredUrl(originalUrl, source.prefix);
            {
                std::lock_guard<std::mutex> lock(mutex_);
                activeSource_ = source.label;
                totalBytes_ = asset.size;
                downloadedBytes_ = 0;
                if (!shouldCancel()) phase_ = "connecting";
            }

            std::string fetchError;
            std::atomic<bool> timedOut{false};
            const auto attemptCancelled = [&] {
                return shouldCancel() || timedOut.load(std::memory_order_acquire);
            };
            const auto started = std::chrono::steady_clock::now();
            auto lastProgress = started;
            std::uint64_t previousSize = 0;
            std::string timeoutError;
            // (time, bytes) samples; the front is the newest one at least slowWindow old.
            std::deque<std::pair<std::chrono::steady_clock::time_point, std::uint64_t>> samples;
            samples.emplace_back(started, 0);
            const auto timeoutSeconds = static_cast<int>(std::clamp<long long>(
                (downloadPolicy_.attemptTimeout.count() + 999) / 1000, 1, 20 * 60));
            const bool segmented = source.official &&
                asset.size >= (std::max<std::uint64_t>)(downloadPolicy_.segmentThreshold, 1) &&
                downloadPolicy_.officialSegments > 1 && (rangeFetch_ || !fetch_);
            std::atomic<std::uint64_t> segmentedBytes{0};
            auto transfer = std::async(std::launch::async, [&] {
                const auto single = [&] {
                    return fetch_
                        ? fetch_(url, partial, asset.size + 1, timeoutSeconds, fetchError,
                                 attemptCancelled)
                        : fetchToFile(url, partial, asset.size + 1, timeoutSeconds, fetchError,
                                      attemptCancelled);
                };
                if (!segmented) return single();
                if (fetchSegmented(url, partial, asset.size, timeoutSeconds, fetchError,
                        attemptCancelled, [&](std::uint64_t bytes) {
                            segmentedBytes.store(bytes, std::memory_order_release);
                        })) {
                    return true;
                }
                if (attemptCancelled() || fetchError.find("byte range") == std::string::npos)
                    return false;
                DICE_LOG_WARN("{} 不支持分段下载，改为单线下载。", source.label);
                fetchError.clear();
                return single();
            });
            while (transfer.wait_for(downloadPolicy_.pollInterval) != std::future_status::ready) {
                std::error_code progressError;
                const auto currentSize = segmented && segmentedBytes.load(std::memory_order_acquire) > 0
                    ? segmentedBytes.load(std::memory_order_acquire)
                    : fs::file_size(partial, progressError);
                const auto now = std::chrono::steady_clock::now();
                if (!progressError) {
                    if (currentSize > previousSize) {
                        lastProgress = now;
                        previousSize = currentSize;
                    }
                    samples.emplace_back(now, static_cast<std::uint64_t>(currentSize));
                    while (samples.size() > 1 && now - samples[1].first >= downloadPolicy_.slowWindow)
                        samples.pop_front();
                    std::lock_guard<std::mutex> lock(mutex_);
                    downloadedBytes_ = (std::min)(
                        static_cast<std::uint64_t>(currentSize), asset.size);
                    if (currentSize > 0 && !shouldCancel()) phase_ = "downloading";
                }
                if (attemptCancelled()) continue;
                if (now - lastProgress >= downloadPolicy_.idleTimeout ||
                    now - started >= downloadPolicy_.attemptTimeout) {
                    timeoutError = now - lastProgress >= downloadPolicy_.idleTimeout
                        ? "download stalled: no new data received"
                        : "download attempt timed out";
                    timedOut.store(true, std::memory_order_release);
                    continue;
                }
                const auto& oldest = samples.front();
                const auto span = now - oldest.first;
                if (hasNextSource && span >= downloadPolicy_.slowWindow && previousSize < asset.size) {
                    const double seconds = std::chrono::duration<double>(span).count();
                    const double rate = static_cast<double>(previousSize - (std::min)(oldest.second, previousSize)) / seconds;
                    const double eta = std::chrono::duration<double>(downloadPolicy_.slowEta).count();
                    if (rate * eta < static_cast<double>(asset.size - previousSize)) {
                        const auto kib = static_cast<long long>(rate / 1024.0);
                        timeoutError = "download too slow: about " + std::to_string(kib) + " KB/s";
                        DICE_LOG_WARN("{} 下载过慢（约 {} KB/s），改用下一个下载源。", source.label, kib);
                        timedOut.store(true, std::memory_order_release);
                    }
                }
            }
            bool fetched = false;
            try {
                fetched = transfer.get();
            } catch (const std::exception& ex) {
                fetchError = ex.what();
            } catch (...) {
                fetchError = "download transfer failed";
            }
            if (!fetched || attemptCancelled()) {
                // Remove only this attempt's partial file, never a verified cache.
                fs::remove(partial, ec);
                if (shouldCancel()) {
                    error = "update operation cancelled";
                    return false;
                }
                if (!failures.empty()) failures += "; ";
                failures += source.label;
                if (downloadName != asset.name) failures += " (" + downloadName + ")";
                failures += ": " + (!timeoutError.empty() ? timeoutError :
                    fetchError.empty() ? "download failed" : fetchError);
                // Changing an asset filename cannot fix a stalled connection.
                if (timedOut.load(std::memory_order_acquire)) break;
                continue;
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                downloadedBytes_ = asset.size;
                if (!shouldCancel()) phase_ = "verifying";
            }
            const auto size = fs::file_size(partial, ec);
            std::string actualDigest;
            std::string digestError;
            const bool verified = !ec && size == asset.size &&
                sha256File(partial, actualDigest, digestError, shouldCancel) &&
                lower(actualDigest) == asset.sha256;
            if (!verified) {
                fs::remove(partial, ec);
                if (shouldCancel()) {
                    error = "update operation cancelled";
                    return false;
                }
                if (!failures.empty()) failures += "; ";
                failures += source.label;
                if (downloadName != asset.name) failures += " (" + downloadName + ")";
                failures += ": size or SHA-256 mismatch";
                DICE_LOG_WARN("更新包 {}（来自 {}）未通过完整性校验，已拒绝安装。",
                    downloadName, source.label);
                continue;
            }

            const fs::path oldArchive = downloads /
                (asset.name + ".old-" + updaterTemporarySuffix());
            if (fs::exists(archive, ec)) {
                fs::rename(archive, oldArchive, ec);
                if (ec) {
                    fs::remove(partial, ec);
                    error = "cannot replace cached update archive: " + ec.message();
                    return false;
                }
            }
            fs::rename(partial, archive, ec);
            if (ec) {
                if (fs::exists(oldArchive)) fs::rename(oldArchive, archive, ec);
                fs::remove(partial, ec);
                error = "cannot finalize update archive: " + ec.message();
                return false;
            }
            fs::remove(oldArchive, ec);
            // A newer package supersedes every one cached before it.
            try {
                std::uint64_t freed = 0;
                for (const auto& entry : fs::directory_iterator(downloads, ec)) {
                    if (entry.path() != archive && !isUpdaterScratch(entry.path().filename().string()))
                        removeUpdatePath(entry.path(), freed);
                }
            } catch (const std::exception& ex) {
                DICE_LOG_WARN("清理旧的更新包失败：{}", ex.what());
            }

            {
                std::lock_guard<std::mutex> lock(mutex_);
                downloadedBytes_ = asset.size;
                totalBytes_ = asset.size;
            }
            if (downloadName != asset.name) {
                DICE_LOG_INFO("已将旧版更新清单的安装包名称 {} 兼容为 {}。",
                    asset.name, downloadName);
            }
            usedSource = source.label;
            return true;
        }
    }
    error = failures.empty() ? "no verified download source is available" : failures;
    return false;
}

bool UpdateService::prepareStage(const fs::path& archive,
                                 const ReleaseManifest& manifest,
                                 std::string& error) {
    if (looksLikeAndroidApk(archive))
        return prepareApkUpdateStage(archive, manifest, error);

    const auto sequence = updaterTemporarySuffix();
    const fs::path updates = fs::path("updates");
    const fs::path extractRoot = updates / ("extract-" + sequence);
    const fs::path pendingNew = updates / ("pending-new-" + sequence);
    const fs::path pending = updates / "pending";
    const fs::path pendingOld = updates / ("pending-old-" + sequence);
    std::error_code ec;
#ifndef _WIN32
    try { posix::safeParents(fs::current_path(), extractRoot / "probe", false); }
    catch (const std::exception& ex) { error = ex.what(); return false; }
#endif

    fs::remove_all(extractRoot, ec);
    fs::remove_all(pendingNew, ec);
    fs::remove_all(pendingOld, ec);
    fs::create_directories(extractRoot, ec);
    if (ec) {
        error = "cannot create update extraction directory: " + ec.message();
        return false;
    }

    const auto shouldCancel = [this] {
        return stopping_.load(std::memory_order_acquire) ||
            downloadCancelled_.load(std::memory_order_acquire);
    };
#if defined(_WIN32)
    const std::wstring archiveText = fs::absolute(archive).wstring();
    const std::wstring extractText = fs::absolute(extractRoot).wstring();
    if (archiveText.find(L'"') != std::wstring::npos || extractText.find(L'"') != std::wstring::npos) {
        error = "update path contains unsupported quote characters";
        fs::remove_all(extractRoot, ec);
        return false;
    }

    const std::string tar = dice::proc::systemTool("tar.exe");
    const fs::path archivePath = fs::absolute(archive);
    const dice::proc::Result listed =
        dice::proc::runPathsCancellable(
            tar, {"-tf", archivePath}, shouldCancel, 8 * 1024 * 1024);
    const std::string& listing = listed.output;
    if (listed.cancelled) {
        error = "update operation cancelled";
        fs::remove_all(extractRoot, ec);
        return false;
    }
    if (listed.exitCode != 0 || listed.truncated || listing.empty()) {
        error = "cannot inspect the update archive";
        fs::remove_all(extractRoot, ec);
        return false;
    }

    std::istringstream entries(listing);
    std::string entry;
    std::size_t entryCount = 0;
    while (std::getline(entries, entry)) {
        if (++entryCount > 20000 || !archiveEntrySafe(entry)) {
            error = "update archive contains an unsafe path";
            fs::remove_all(extractRoot, ec);
            return false;
        }
    }

    const dice::proc::Result extracted =
        dice::proc::runPathsCancellable(
            tar, {"-xf", archivePath, "-C", fs::absolute(extractRoot)},
            shouldCancel, 4096);
    if (extracted.cancelled) {
        error = "update operation cancelled";
        fs::remove_all(extractRoot, ec);
        return false;
    }
    if (extracted.exitCode != 0) {
        error = "cannot extract the update archive";
        fs::remove_all(extractRoot, ec);
        return false;
    }
#else
    if (!extractPosixUpdate(fs::absolute(archive), fs::absolute(extractRoot), error, shouldCancel)) {
        fs::remove_all(extractRoot, ec);
        return false;
    }
#endif

    fs::path packageRoot;
    const fs::path coreRelative =
#if defined(_WIN32)
        fs::path("app") / "dice-next-core.exe";
#else
        "dice-next-server";
#endif
    if (fs::is_regular_file(extractRoot / coreRelative, ec)) {
        packageRoot = extractRoot;
    } else {
        for (const auto& candidate : fs::directory_iterator(extractRoot, ec)) {
            if (ec) break;
            if (candidate.is_directory(ec) &&
                fs::is_regular_file(candidate.path() / coreRelative, ec)) {
                if (!packageRoot.empty()) {
                    error = "update archive has multiple package roots";
                    fs::remove_all(extractRoot, ec);
                    return false;
                }
                packageRoot = candidate.path();
            }
        }
    }

#if defined(_WIN32)
    const auto missing = packageRoot.empty()
        ? std::vector<std::string>{"package root"}
        : missingWindowsPackageComponents(packageRoot);
    if (!missing.empty()) {
        std::ostringstream details;
        for (std::size_t i = 0; i < missing.size(); ++i) {
            if (i) details << ", ";
            details << missing[i];
        }
        error = "downloaded archive is not a complete Dice!Next Windows package; missing: " +
            details.str();
        fs::remove_all(extractRoot, ec);
        return false;
    }
#else
    try {
        if (packageRoot.empty()) throw std::runtime_error("update archive has no POSIX package root");
        posix::validatePackage(packageRoot);
    } catch (const std::exception& ex) {
        error = ex.what();
        fs::remove_all(extractRoot, ec);
        return false;
    }
#endif
    {
        std::error_code sizeEc;
        const auto archiveSize = fs::file_size(archive, sizeEc);
        nlohmann::json metadata{
            {"schema", 1},
            {"tag", manifest.tag},
            {"version", manifest.version},
            {"build", manifest.build},
            {"asset_name", archive.filename().string()},
            {"asset_size", sizeEc ? std::uint64_t(0) : static_cast<std::uint64_t>(archiveSize)},
            {"release_notes", releaseNotesPreview(manifest.releaseNotes)},
            {"staged_at", epochSeconds()},
            {"install_plan_enabled", false},
            {"auto_install_authorized", false}
        };
        std::ofstream output(packageRoot / "update.json", std::ios::binary | std::ios::trunc);
        output << metadata.dump(2) << '\n';
        if (!output) {
            error = "cannot write staged update metadata";
            fs::remove_all(extractRoot, ec);
            return false;
        }
        // Never accept a restart permission carried inside the downloaded archive.
        fs::remove(packageRoot / kUpdateInstallOnRestartFile, ec);
        if (ec) {
            error = "cannot discard archived installation permission: " + ec.message();
            fs::remove_all(extractRoot, ec);
            return false;
        }
        // Create the gate before publishing the stage. Only a completed download
        // or an explicit policy change may authorize installation on restart.
        std::ofstream hold(packageRoot / kUpdateHoldFile, std::ios::binary | std::ios::trunc);
        hold << "Installation requires explicit authorization from the core.\n";
        hold.close();
        if (!hold) {
            error = "cannot hold staged update for installation";
            fs::remove_all(extractRoot, ec);
            return false;
        }
    }

    ec = renameUpdateDirectory(packageRoot, pendingNew, shouldCancel);
    if (ec) {
        error = "cannot prepare staged update: " + ec.message();
        fs::remove_all(extractRoot, ec);
        fs::remove_all(pendingNew, ec);
        return false;
    }
    fs::remove_all(extractRoot, ec);

    if (shouldCancel()) {
        fs::remove_all(pendingNew, ec);
        error = "update operation cancelled";
        return false;
    }
    bool hadPending = fs::exists(pending, ec);
    if (hadPending) {
        ec = renameUpdateDirectory(pending, pendingOld, shouldCancel);
        if (ec) {
            error = "cannot rotate previous staged update: " + ec.message();
            fs::remove_all(pendingNew, ec);
            return false;
        }
    }

    ec = renameUpdateDirectory(pendingNew, pending, shouldCancel);
    if (ec) {
        std::error_code restoreError;
        if (hadPending) fs::rename(pendingOld, pending, restoreError);
        fs::remove_all(pendingNew, restoreError);
        error = "cannot activate staged update: " + ec.message();
        return false;
    }
    fs::remove_all(pendingOld, ec);
    return true;
}

void UpdateService::doDownload() {
    ReleaseManifest manifest;
    const auto recommended = recommendedMirrors();
    const auto configured = configuredSources(settings(), recommended);
    std::vector<Source> sources;
    bool automatic = false;
    std::string initialError;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        automatic = automaticDownload_;
        if (!downloadSupported()) {
            initialError = containerUpdateError();
        } else if (!hasLatest_ || !updateAvailable_) {
            initialError = "no newer release is available";
        } else {
            manifest = latest_;
            // A settings save can race an in-flight check. Reuse probe ordering,
            // but never reuse a source excluded by the current configuration.
            for (const auto& cached : sourceOrder_) {
                const auto found = std::find_if(configured.begin(), configured.end(),
                    [&](const Source& source) { return source.prefix == cached.prefix; });
                if (found != configured.end()) sources.push_back(*found);
            }
            for (const auto& source : configured) {
                if (std::none_of(sources.begin(), sources.end(), [&](const Source& existing) {
                        return existing.prefix == source.prefix;
                    })) sources.push_back(source);
            }
            std::stable_partition(sources.begin(), sources.end(),
                [](const Source& source) { return !source.official; });
            // The recommendation was measured elsewhere, so it only orders the
            // mirrors among themselves. What the last check saw from here still
            // decides whether GitHub goes before them, and mirrors that did not
            // answer while others did go last. downloadAsset still leaves any
            // of them that turns out to be slow here.
            if (!recommended.empty() && !sources.empty()) {
                const bool githubFirst = sources.front().trusted;
                const bool compared = std::any_of(sourceOrder_.begin(), sourceOrder_.end(),
                    [](const Source& source) { return !source.trusted && source.answered; });
                const auto tier = [&](const Source& source) {
                    if (source.official) return 3;
                    if (source.trusted) return githubFirst ? 0 : 1;
                    const bool silent = compared && std::any_of(sourceOrder_.begin(),
                        sourceOrder_.end(), [&](const Source& seen) {
                            return seen.prefix == source.prefix && !seen.answered;
                        });
                    return silent ? 2 : githubFirst ? 1 : 0;
                };
                sources = configured;
                std::stable_sort(sources.begin(), sources.end(),
                    [&](const Source& left, const Source& right) { return tier(left) < tier(right); });
            }
        }
    }

    auto fail = [&](std::string message) {
        if (stopping_.load(std::memory_order_acquire)) return;
        bool cancelled = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (stopping_.load(std::memory_order_acquire)) return;
            cancelled = downloadCancelled_.load(std::memory_order_acquire);
            phase_ = cancelled ? "cancelled" : "error";
            error_ = cancelled ? "" : message;
            downloadActive_ = false;
            automaticDownload_ = false;
        }
        if (cancelled) return;
        writeLog(DICE_LOG_SOURCE,LogLevel::Error,"自动更新","更新包下载失败：" + message + "；尚未进入安装阶段。",{{"notice_event","update_error"}});
        {
            emitNotification("update_error",
                "Dice!Next 自动更新失败" +
                (manifest.tag.empty() ? std::string() : "：" + manifest.tag) +
                "\n失败阶段：下载／校验／准备更新包\n当前版本：" + releaseTag()
                + "\n运行平台：" + currentOs() + " / " + currentArch()
                + "\n原因：" + message + "\n本次尚未替换程序文件，继续运行当前版本。");
        }
    };

    if (!initialError.empty()) {
        fail(std::move(initialError));
        return;
    }
    if (downloadCancelled_.load(std::memory_order_acquire)) {
        fail("update operation cancelled");
        return;
    }

    const ReleaseAsset* asset = selectAsset(manifest, currentOs(), currentArch());
    if (!asset) {
        fail("latest release has no matching platform asset");
        return;
    }

    fs::path archive;
    std::string usedSource;
    std::string downloadError;
    if (!downloadAsset(manifest, *asset, sources, archive, usedSource, downloadError)) {
        fail(std::move(downloadError));
        return;
    }

    std::string stageError;
#if defined(_WIN32)
    const bool prepare = true;
#else
    const bool prepare = installSupported();
#endif
    if (prepare) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (!downloadCancelled_.load(std::memory_order_acquire)) phase_ = "preparing";
        }
        if (!prepareStage(archive, manifest, stageError)) {
            fail(std::move(stageError));
            return;
        }
    }

    Settings current;
    bool installQueued = false;
    std::string pendingError;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        current = settings();
        if (stopping_.load(std::memory_order_acquire)) return;
        downloadActive_ = false;
        automaticDownload_ = false;
        activeSource_ = usedSource;
        error_.clear();
        if (downloadCancelled_.load(std::memory_order_acquire)) {
            phase_ = "cancelled";
            return;
        }
        phase_ = prepare ? "staged" : "downloaded";
        DICE_LOG_SUCCESS("更新 {} 已从 {} 下载至 {}，完整性校验通过；当前程序尚未替换。",
            manifest.tag, usedSource, archive.string());

        if (!reconcilePendingLocked(current, pendingError, true)) {
            phase_ = "error";
            error_ = pendingError;
#if !defined(__ANDROID__)
        } else if (current.action == "install" && !current.scheduledInstall && installSupported()) {
            phase_ = "installing";
            job_ = Job::install;
            scheduledInstallJob_ = false;
            installQueued = true;
            wake_.notify_all();
#endif
        }
    }

    if (!pendingError.empty()) {
        if (automatic) emitNotification("update_error", "Dice!Next 更新包已下载，但无法保存安装计划：" + pendingError);
        return;
    }

    if (automatic && !stopping_.load(std::memory_order_acquire)) {
        emitNotification("update_result",
            "Dice!Next 自动更新包已下载并通过 SHA-256 校验：" + manifest.tag +
            "\n下载源：" + usedSource +
            "\n平台包：" + asset->name + "\n校验结果：文件大小与 SHA-256 均通过；尚未完成安装。" +
            (installQueued ? "\n即将重启并安装更新。" : current.scheduledInstall && current.action == "install"
                ? "\n将在服务器时区的 " + current.installTime + " 安装更新。"
                : "\n更新包已准备完成，等待手动安装。"));
    }
}
void UpdateService::doInstall() {
    auto fail = [&](const std::string& message) {
        {
            std::lock_guard<std::mutex> lock(mutex_);
            phase_ = "error";
            error_ = message;
            // Do not retry a failed restart every minute (or after a restart).
            if (scheduledInstallJob_) {
                scheduledInstallAt_ = 0;
                const fs::path path = fs::path("updates") / "pending" / "update.json";
                try {
                    std::string ignored;
                    auto metadata = Json::parse(readFileLimited(path, 64 * 1024, ignored));
                    metadata["install_plan_enabled"] = false;
                    metadata["install_at"] = 0;
                    if (!writePendingMetadata(path, metadata, ignored)) DICE_LOG_WARN("{}", ignored);
                } catch (const std::exception& ex) {
                    DICE_LOG_WARN("失败的更新安装计划清理未完成：{}", ex.what());
                }
                scheduledInstallJob_ = false;
            }
        }
        writeLog(DICE_LOG_SOURCE,LogLevel::Error,"自动更新","更新安装尝试失败：" + message + "；当前程序状态以安装器实际结果为准。",{{"notice_event","update_error"}});
        emitNotification("update_error",
            "Dice!Next 更新安装失败。\n当前运行版本：" + releaseTag()
            + "\n失败阶段：提交安装／重启\n原因：" + message
            + "\n请查看后台更新状态与 updates 中的安装日志，确认文件替换结果后再重试。");
    };

    if (!downloadSupported()) {
        fail(containerUpdateError());
        return;
    }
    if (!installSupported() || !fs::is_directory(fs::path("updates") / "pending")) {
        fail("staged update cannot be installed in the current launch mode");
        return;
    }

#if defined(__ANDROID__)
    {
        const fs::path stage = fs::path("updates") / "pending";
        std::error_code ec;
        fs::path apk;
        for (const auto& entry : fs::directory_iterator(stage, ec)) {
            if (ec) break;
            if (entry.is_regular_file(ec) && looksLikeAndroidApk(entry.path())) {
                apk = entry.path();
                break;
            }
        }
        if (apk.empty()) {
            fail("staged update has no Android APK");
            return;
        }
        std::string installError;
        if (!androidInstallApk(fs::absolute(apk).string(), installError)) {
            fail(installError.empty() ? "cannot open the Android package installer" : installError);
            return;
        }
        {
            std::lock_guard<std::mutex> lock(mutex_);
            phase_ = "staged";
            error_.clear();
        }
        DICE_LOG_INFO("已打开系统安装器安装 {}；用户确认后才会替换当前应用。", apk.filename().string());
        return;
    }
#endif

    DICE_LOG_INFO("已向程序管理器提交待更新包，开始安装与重启；此时尚不能确认更新完成。");
    {
        std::unique_lock<std::mutex> lock(mutex_);
        if (wake_.wait_for(lock, std::chrono::milliseconds(350), [&] {
                return stopping_.load(std::memory_order_acquire);
            })) {
            return;
        }
    }
    if (restart_) {
        const fs::path stage = fs::path("updates") / "pending";
        std::string authorizationError;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            if (scheduledInstallJob_) {
                const Settings current = settings();
                std::string pendingError;
                if (!reconcilePendingLocked(current, pendingError) || scheduledInstallAt_ <= 0 || now() < scheduledInstallAt_) {
                    if (!pendingError.empty()) { phase_ = "error"; error_ = pendingError; }
                    return;
                }
                phase_ = "installing";
            }
            std::error_code ec;
            fs::remove(stage / kUpdateHoldFile, ec);
            if (ec) {
                authorizationError = "cannot authorize staged installation: " + ec.message();
            } else {
                scheduledInstallAt_ = 0;
            }
        }
        if (!authorizationError.empty()) { fail(authorizationError); return; }
        try { restart_(); }
        catch (...) {
            std::ofstream(stage / kUpdateHoldFile) << "Installation interrupted.\n";
            fail("restart callback failed; staged update remains held");
        }
    } else {
        fail("restart callback is not available");
    }
}
}  // namespace dice::update
