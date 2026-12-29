#pragma once

#include "../storage/legacy_import_resources.h"
#include <chrono>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>

namespace dice::openopq {

// Each adapter pins its executable before verification, including the interval
// between the download and spawning the child. Never hold this lock during I/O
// to the download service or while waiting for another account to exit.
class BinaryCache {
    using Path = std::filesystem::path;
    using Time = std::chrono::steady_clock::time_point;
    struct Version {
        unsigned users = 0;
        bool superseded = false;
    };
    const Path root_;
    std::mutex mutex_;
    std::map<Path, Version> versions_;
    Path current_;
    Time currentManifest_{};

    bool usableRoot() const {
        return !migration_resources::isLink(root_.parent_path()) && !migration_resources::isLink(root_);
    }

    void discard(const Path& dir) const {
        namespace fs = std::filesystem;
        std::error_code ec;
        if (!usableRoot() || migration_resources::isLink(dir) || !fs::is_directory(dir, ec) ||
            !fs::is_regular_file(current_, ec) || fs::equivalent(dir, current_.parent_path(), ec) || ec) return;
        // Remove only our own files. Leave unknown contents and links intact.
        for (const auto* name : {"openopq", "openopq.exe", "openopq.partial", "openopq.exe.partial"}) {
            const auto file = dir / name;
            if (!migration_resources::isLink(file) && fs::is_regular_file(file, ec)) fs::remove(file, ec);
        }
        if (fs::is_empty(dir, ec) && !ec) fs::remove(dir, ec);
    }

    void activate(const Path& executable, Time manifestTime) {
        namespace fs = std::filesystem;
        std::lock_guard lock(mutex_);
        std::error_code ec;
        const auto dir = executable.parent_path();
        if (!usableRoot() || migration_resources::isLink(dir) || migration_resources::isLink(executable) ||
            !fs::is_regular_file(executable, ec)) return;
        auto& versionInUse = versions_.at(dir);
        // Each API key caches its own manifest. A slow start or retry with an
        // older cached response must not retire a newer working executable.
        if (manifestTime < currentManifest_ && fs::is_regular_file(current_, ec)) {
            versionInUse.superseded = executable != current_;
            return;
        }
        current_ = executable;
        currentManifest_ = manifestTime;
        versionInUse.superseded = false;
        fs::directory_iterator it(root_, ec), end;
        for (; !ec && it != end; it.increment(ec)) {
            const auto& candidate = it->path();
            if (candidate == dir || migration_resources::isLink(candidate)) continue;
            const auto version = candidate.filename().string();
            // Release tags include v1.3.0-rc.1, dz-1.3.4 and plain numbers.
            const auto first = version.starts_with("dz-") ? 3u : version.starts_with("v") ? 1u : 0u;
            if (first >= version.size() || version[first] < '0' || version[first] > '9' ||
                version.find_first_not_of("0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ._-") != std::string::npos)
                continue;
            if (auto active = versions_.find(candidate); active != versions_.end())
                active->second.superseded = true;
            else discard(candidate);
        }
    }

public:
    explicit BinaryCache(Path root) : root_(std::move(root)) {}

    class Use {
        BinaryCache& cache_;
        const Path dir_;
        const Time manifestTime_;
    public:
        Use(BinaryCache& cache, const std::string& version, Time manifestTime)
            : cache_(cache), dir_(cache.root_ / version), manifestTime_(manifestTime) {
            std::lock_guard lock(cache_.mutex_);
            ++cache_.versions_[dir_].users;
        }
        Use(const Use&) = delete;
        Use& operator=(const Use&) = delete;
        const Path& directory() const { return dir_; }
        void started(const Path& executable) noexcept {
            // Housekeeping must never interrupt child supervision.
            try { cache_.activate(executable, manifestTime_); } catch (const std::exception&) {}
        }
        ~Use() {
            std::lock_guard lock(cache_.mutex_);
            auto entry = cache_.versions_.find(dir_);
            if (--entry->second.users == 0) {
                if (entry->second.superseded) {
                    try { cache_.discard(dir_); } catch (const std::exception&) {}
                }
                cache_.versions_.erase(entry);
            }
        }
    };
};

} // namespace dice::openopq
