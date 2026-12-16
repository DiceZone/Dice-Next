#include "storage_service.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <array>
#include <chrono>
#include <map>
#include <regex>
#include <set>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __ANDROID__
#include <dlfcn.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif
#endif

namespace dice::storage_usage {
namespace fs = std::filesystem;
using J = nlohmann::json;
using namespace std::chrono_literals;

fs::path coreBinary() {
#ifdef _WIN32
    std::wstring path(32768, L'\0');
    const auto n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    return n && n < path.size() ? fs::path(path.substr(0, n)) : fs::path{};
#elif defined(__ANDROID__)
    // /proc/self/exe is app_process, not the native core shipped in the APK.
    Dl_info module{};
    if (dladdr(reinterpret_cast<void*>(&coreBinary), &module) && module.dli_fname)
        return module.dli_fname;
    return {};
#elif defined(__APPLE__)
    uint32_t n = 0;
    _NSGetExecutablePath(nullptr, &n);
    std::vector<char> path(n);
    return _NSGetExecutablePath(path.data(), &n) == 0 ? fs::path(path.data()) : fs::path{};
#else
    std::error_code ec;
    return fs::read_symlink("/proc/self/exe", ec);
#endif
}

namespace {
constexpr std::array cleanable{"logs", "transfers", "exports", "updates"};
struct Bucket { uintmax_t bytes = 0, count = 0; };
struct Candidate {
    fs::path relative;
    uintmax_t size;
    fs::file_time_type modified;
};

bool isLink(const fs::path& path, fs::file_status status) {
#ifdef _WIN32
    const auto attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
#else
    (void)path;
#endif
    return fs::is_symlink(status);
}

bool realDirectory(const fs::path& path, std::error_code& ec) {
    const auto status = fs::symlink_status(path, ec);
    return fs::is_directory(status) && !isLink(path, status);
}

// Only recognize the exact scratch names produced by the relevant writers.
// In particular data/images/cache/{chat,log} can hold the only copy of an image.
std::string categoryFor(const fs::path& path, fs::file_time_type::duration age) {
    static const std::regex log(R"(^dice-[0-9]{8}-[0-9]{6}-[0-9]+_[0-9]{4}-[0-9]{2}-[0-9]{2}\.(log|jsonl)$)");
    static const std::regex transfer(R"(^gf_[0-9]+_[0-9]+\.bin$)");
    static const std::regex folder("^[a-f0-9]{32}$");
    static const std::regex partial(R"(^DiceNext-[A-Za-z0-9._()-]+\.part-[0-9]+-[0-9a-f]+-[0-9]+$)");
    const auto parent = path.parent_path();
    const auto name = path.filename().generic_u8string();
    const std::string file(name.begin(), name.end());
    if (age > 7*24h && parent == "data/logs/app" && std::regex_match(file, log)) return "logs";
    if (age > 1h && parent == "data/tmp" && std::regex_match(file, transfer)) return "transfers";
    if (age > 24h && parent.parent_path() == "data/image-tmp" && file == "images.zip") {
        const auto directory = parent.filename().u8string();
        if (std::regex_match(std::string(directory.begin(), directory.end()), folder)) return "exports";
    }
    if (age > 24h && parent == "updates/downloads" && std::regex_match(file, partial)) return "updates";
    if (parent == "data/backups") return "backups";
    if (path.extension() == ".db" || file.ends_with(".db-wal") || file.ends_with(".db-shm")) return "databases";
    if (path.generic_u8string().starts_with(u8"data/images/")) return "images";
    return "other";
}

// Recheck the entire path and the file observed during the confirmation scan.
// On POSIX pin the parent directory so renaming it cannot redirect unlinkat.
bool erase(const fs::path& root, const Candidate& item) {
    std::error_code ec;
    const auto file = root / item.relative;
    const auto status = fs::symlink_status(file, ec);
    if (!fs::is_regular_file(status) || isLink(file, status) || fs::hard_link_count(file, ec) != 1 || ec ||
        fs::file_size(file, ec) != item.size || ec ||
        fs::last_write_time(file, ec) != item.modified || ec) return false;
#ifdef _WIN32
    auto parent = root;
    for (const auto& part : item.relative.parent_path()) {
        parent /= part;
        if (!realDirectory(parent, ec)) return false;
    }
    return DeleteFileW(file.c_str()) != 0;
#else
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW;
    int dir = ::open(root.c_str(), flags);
    if (dir < 0) return false;
    for (const auto& part : item.relative.parent_path()) {
        const int next = ::openat(dir, part.c_str(), flags);
        ::close(dir);
        if (next < 0) return false;
        dir = next;
    }
    const auto name = item.relative.filename();
    struct stat st{};
    const bool removed = ::fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 &&
        S_ISREG(st.st_mode) && static_cast<uintmax_t>(st.st_size) == item.size &&
        ::unlinkat(dir, name.c_str(), 0) == 0;
    ::close(dir);
    return removed;
#endif
}
} // namespace

J scan(const Locations& paths, const J& request) {
    std::set<std::string> selected;
    if (!request.is_null()) {
        if (!request.is_object() || !request.contains("categories") || !request.at("categories").is_array() ||
            request.at("categories").empty() || request.at("categories").size() > cleanable.size() ||
            !request.contains("scan_id") || !request.at("scan_id").is_string())
            throw std::invalid_argument("invalid cleanup request");
        for (const auto& key : request.at("categories")) {
            if (!key.is_string() || std::find(cleanable.begin(), cleanable.end(), key.get_ref<const std::string&>()) == cleanable.end() ||
                !selected.insert(key.get<std::string>()).second)
                throw std::invalid_argument("invalid category");
        }
    }
    const auto root = fs::absolute(paths.root).lexically_normal();
    const auto db = (root / paths.database).lexically_normal();
    const auto now = fs::file_time_type::clock::now();
    std::map<std::string, Bucket> buckets;
    for (auto key : cleanable) buckets[key] = {};
    std::vector<Candidate> candidates;
    bool incomplete = false;
    uintmax_t total = 0;
    std::size_t fingerprint = 0;
    auto count = [&](const fs::path& file, bool external = false) {
        std::error_code ec;
        const auto size = fs::file_size(file, ec);
        if (ec) { incomplete = true; return; }
        const auto time = fs::last_write_time(file, ec);
        if (ec) { incomplete = true; return; }
        const auto relative = file.lexically_relative(root);
        auto key = external || file == db ? "databases" : categoryFor(relative, now - time);
        // A custom database name is not necessarily a .db file. Protect aliases
        // (including case-insensitive paths) and leave hard-linked files alone.
        if (std::find(cleanable.begin(), cleanable.end(), key) != cleanable.end()) {
            if (fs::hard_link_count(file, ec) != 1 || ec) key = "other";
            else if (!paths.database.empty() && fs::equivalent(file, db, ec)) key = "databases";
        }
        auto& bucket = buckets[key];
        bucket.bytes += size;
        ++bucket.count;
        total += size;
        if (std::find(cleanable.begin(), cleanable.end(), key) == cleanable.end()) return;
        // Order-independent change detector, not an authorization token.
        const auto ticks = static_cast<std::uint64_t>(time.time_since_epoch().count());
        fingerprint += fs::hash_value(file) ^ std::hash<std::string>{}(
            std::to_string(size) + ":" + std::to_string(ticks));
        if (selected.contains(key)) candidates.push_back({relative, size, time});
    };
    std::error_code ec;
    for (const auto& dir : {root/"data", root/"config", root/"updates"/"downloads"}) {
        if (dir.filename() == "downloads" && !realDirectory(dir.parent_path(), ec)) {
            if (ec != std::errc::no_such_file_or_directory) incomplete = true;
            continue;
        }
        if (!realDirectory(dir, ec)) {
            if (ec != std::errc::no_such_file_or_directory) incomplete = true;
            continue;
        }
        fs::recursive_directory_iterator it(dir, ec), end;
        while (!ec && it != end) {
            std::error_code err;
            const auto status = it->symlink_status(err);
            if (err || isLink(it->path(), status)) {
                it.disable_recursion_pending();
                if (err) incomplete = true;
            } else if (fs::is_regular_file(status)) {
                count(it->path());
            } else if (it.depth() >= 64) {
                it.disable_recursion_pending();
                incomplete = true;
            }
            it.increment(ec);
        }
        if (ec) incomplete = true;
    }
    // A configured database outside the managed tree is counted file by file.
    // Never walk its parent (it may be the user's home or a shared volume).
    if (!paths.database.empty()) {
        auto rel = db.lexically_relative(root).generic_u8string();
        if (!rel.starts_with(u8"data/") && !rel.starts_with(u8"config/") && !rel.starts_with(u8"updates/downloads/")) {
            const auto parent = db.parent_path();
            for (const auto& base : std::set<fs::path>{db, parent/"logs.db", parent/"cards.db", parent/"chat.db"}) {
                for (const auto* suffix : {"", "-wal", "-shm"}) {
                    auto file = base;
                    file += suffix;
                    auto status = fs::symlink_status(file, ec);
                    if (fs::is_regular_file(status) && !isLink(file, status)) count(file, true);
                    else if (ec && ec != std::errc::no_such_file_or_directory) incomplete = true;
                }
            }
        }
    }

    const auto scanId = std::to_string(fingerprint);
    const bool stale = !selected.empty() && request.at("scan_id") != scanId;
    uintmax_t removed = 0, released = 0, failed = 0;
    if (!stale) {
        for (const auto& item : candidates) {
            if (erase(root, item)) { ++removed; released += item.size; }
            else ++failed;
        }
    }
    if (removed || failed) {
        auto updated = scan(paths, nullptr);
        updated["removed"] = removed;
        updated["released_bytes"] = released;
        updated["failed"] = failed;
        return updated;
    }
    J categories = J::array();
    for (const auto& [id, bucket] : buckets) {
        categories.push_back({{"id", id}, {"count", bucket.count}, {"bytes", bucket.bytes},
                              {"cleanable", std::find(cleanable.begin(), cleanable.end(), id) != cleanable.end()}});
    }
    std::stable_sort(categories.begin(), categories.end(), [](const J& a, const J& b) {
        return a.at("bytes") > b.at("bytes");
    });
    J result{{"data_bytes", total}, {"categories", categories}, {"incomplete", incomplete},
             {"scan_id", scanId}, {"stale", stale}, {"removed", 0}, {"released_bytes", 0}, {"failed", 0}};
    const auto bytes = fs::file_size(paths.binary, ec);
    if (!ec) result["core_bytes"] = bytes;
    return result;
}
} // namespace dice::storage_usage
