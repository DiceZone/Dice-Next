#pragma once

#include "backup_archive.h"
#include "../storage/legacy_import_reporting.h"
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <charconv>
#include <map>
#include <memory>
#include <set>

namespace dice::legacy_archive {
namespace fs = std::filesystem;
namespace res = migration_resources;
using Clock = std::chrono::steady_clock;

inline constexpr std::uint64_t maxUpload = 2ull * 1024 * 1024 * 1024;
inline constexpr backup::ZipLimits limits{8ull * 1024 * 1024 * 1024, 100000};

inline std::uint64_t byteCount(std::string_view input) {
    std::uint64_t n = 0;
    auto result = std::from_chars(input.data(), input.data() + input.size(), n);
    if (input.empty() || result.ec != std::errc() || result.ptr != input.data() + input.size())
        throw std::invalid_argument("压缩包分片参数无效");
    return n;
}

inline std::string hex(const unsigned char* bytes, std::size_t size) {
    std::string result;
    for (std::size_t i = 0; i < size; ++i) {
        result += "0123456789abcdef"[bytes[i] >> 4];
        result += "0123456789abcdef"[bytes[i] & 15];
    }
    return result;
}

inline std::string randomId() {
    unsigned char bytes[16];
    if (RAND_bytes(bytes, sizeof(bytes)) != 1) throw std::runtime_error("无法生成上传标识");
    return hex(bytes, sizeof(bytes));
}

// Look for actual source files, irrespective of the name or depth of an outer
// wrapper. Never combine multiple instances or silently pick the first one.
inline fs::path findRoot(const fs::path& extracted, bool seal) {
    std::set<fs::path> roots;
    std::set<fs::path> candidates;
    for (fs::recursive_directory_iterator it(extracted), end; it != end; ++it) {
        const auto& p = it->path();
        const auto name = res::utf8(p.filename());
        if (res::isLink(p)) throw std::runtime_error("压缩包中不允许有链接");
        if (it->is_directory()) {
            if (name == "__MACOSX" || name == ".git") {
                it.disable_recursion_pending();
                continue;
            }
            if (!seal && (name == "user" || name == "conf" || name == "com.w4123.dice" ||
                    name == "PublicDeck" || name == "CardTemp" || name == "selfdata" ||
                    name == "mod" || name == "plugin" || name == "image"))
                candidates.insert(p.parent_path());
        } else if (seal && (name == "serve.yaml" || name == "data.db") &&
                   it->is_regular_file() && it->file_size() > 0) {
            roots.insert(p.parent_path());
        }
    }
    if (!seal) {
        std::set<fs::path> resourcesOnly;
        for (const auto& dir : candidates) {
            if (fs::exists(dir / "serve.yaml") || fs::exists(dir / "data.db") ||
                fs::exists(dir / "default/serve.yaml") || fs::exists(dir / "default/data.db")) continue;
            if (!migration_report::validateRoot(dir).empty()) continue;
            // A full installation may have image/ or plugin/ alongside DiceQQ/.
            // Prefer the actual data tree; still accept a standalone deck backup.
            if (fs::is_directory(dir / "user") || fs::is_directory(dir / "conf") ||
                fs::is_directory(dir / "com.w4123.dice")) roots.insert(dir);
            else resourcesOnly.insert(dir);
        }
        if (roots.empty()) roots.swap(resourcesOnly);
    }
    // A plugin may have its own data.db or image/ tree under a valid source.
    fs::path found;
    for (const auto& dir : roots) {
        if (!found.empty()) {
            if (res::within(found, dir)) {
                const auto rel = dir.lexically_relative(found);
                const auto child = res::utf8(*rel.begin());
                if (child == "scripts" || child == "extensions" || child == "plugins" ||
                    child == "plugin" || child == "mod" || child == "selfdata" ||
                    child == "PublicDeck" || child == "image") continue;
            }
            throw std::runtime_error("压缩包内有多套可导入的数据，请只打包一套骰娘的数据");
        }
        found = dir;
    }
    if (found.empty()) throw std::runtime_error(seal
        ? "未找到海豹数据，请检查 ZIP 内是否包含 serve.yaml 或 data.db"
        : "未找到旧版 Dice! 数据，请检查 ZIP 内的 conf、user 或牌堆等数据目录");
    return found;
}

// The client never supplies a filesystem path. An upload is consumed once,
// and its lifetime covers extraction, the recovery backup and the import.
class Upload {
    fs::path root_;
    std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> digest_{EVP_MD_CTX_new(), EVP_MD_CTX_free};
public:
    const std::uint64_t total;
    std::uint64_t received = 0;
    Clock::time_point lastWrite = Clock::now();
    std::string identity;

    explicit Upload(std::uint64_t size) : total(size) {
        if (!digest_ || EVP_DigestInit_ex(digest_.get(), EVP_sha256(), nullptr) != 1)
            throw std::runtime_error("无法初始化压缩包校验");
        // macOS may expose the temporary directory through /var -> /private/var.
        // Resolve the system path before applying the importer's no-links policy.
        root_ = fs::canonical(fs::temp_directory_path()) / ("dicenext-import-" + randomId());
        if (!fs::create_directory(root_)) throw std::runtime_error("无法创建导入临时目录");
#ifndef _WIN32
        std::error_code ec;
        fs::permissions(root_, fs::perms::owner_all, fs::perm_options::replace, ec);
        if (ec) {
            fs::remove(root_, ec);
            throw std::runtime_error("无法保护导入临时目录");
        }
#endif
    }
    Upload(const Upload&) = delete;
    Upload& operator=(const Upload&) = delete;
    ~Upload() { std::error_code ec; fs::remove_all(root_, ec); }

    void append(std::string_view bytes) {
        std::ofstream out(root_ / "upload.zip", std::ios::binary | std::ios::app);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.close();
        if (!out || EVP_DigestUpdate(digest_.get(), bytes.data(), bytes.size()) != 1)
            throw std::runtime_error("压缩包写入失败，请检查剩余空间");
        received += bytes.size();
        lastWrite = Clock::now();
        if (received == total) {
            unsigned char hash[EVP_MAX_MD_SIZE];
            unsigned int length = 0;
            if (EVP_DigestFinal_ex(digest_.get(), hash, &length) != 1)
                throw std::runtime_error("压缩包校验失败");
            identity = hex(hash, length);
        }
    }

    fs::path extract(bool seal) const {
        const auto dest = root_ / "source";
        const auto result = backup::zipExtract(root_ / "upload.zip", dest, &limits);
        if (result.exitCode != 0) throw std::runtime_error("无法解压 ZIP：" + result.output);
        return findRoot(dest, seal);
    }
};

class Uploads {
    std::mutex mutex_;
    std::map<std::string, std::unique_ptr<Upload>> pending_;
public:
    void expire(Clock::time_point now = Clock::now()) {
        std::lock_guard lock(mutex_);
        std::erase_if(pending_, [&](const auto& item) { return now - item.second->lastWrite > std::chrono::minutes(15); });
    }

    std::string append(std::string id, std::uint64_t total, std::uint64_t offset, std::string_view bytes) {
        if (!total || total > maxUpload || bytes.empty() || bytes.size() > 4 * 1024 * 1024 ||
            offset > total || bytes.size() > total - offset)
            throw std::invalid_argument("ZIP 必须为 1 字节至 2 GiB，单次分片不超过 4 MiB");
        std::lock_guard lock(mutex_);
        if (id.empty() && offset == 0) {
            if (pending_.size() >= 4) throw std::runtime_error("正在上传的压缩包过多，请稍后重试");
            id = randomId();
            pending_.emplace(id, std::make_unique<Upload>(total));
        }
        auto it = pending_.find(id);
        if (it == pending_.end() || it->second->total != total || it->second->received != offset)
            throw std::invalid_argument("压缩包上传已过期或分片顺序不正确，请重新选择");
        try { it->second->append(bytes); }
        catch (...) { pending_.erase(it); throw; }
        return id;
    }

    std::unique_ptr<Upload> take(const std::string& id) {
        std::lock_guard lock(mutex_);
        auto it = pending_.find(id);
        if (it == pending_.end() || it->second->received != it->second->total)
            throw std::invalid_argument("压缩包尚未上传完成或已过期，请重新选择");
        auto upload = std::move(it->second);
        pending_.erase(it);
        return upload;
    }
};
} // namespace dice::legacy_archive
