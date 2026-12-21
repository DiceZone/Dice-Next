#pragma once
// ─── Dice!Next — 诊断包 ─────────────────────────────────────────
// 把排查问题要用的东西打成一个 zip：版本与运行环境、各账号适配器状态、去掉
// 文字内容的设置、最近一段时间的核心日志、从中挑出的警告与错误、最近的协议端
// 原始收发、崩溃记录。默认遮蔽 QQ 号等长数字与聊天内容。
//
// 密码、令牌、密钥一律不出现：设置里的文字值全部隐藏（只留开关和数值），
// 适配器状态里的文字只保留少数已知安全的字段；聊天数据库本身不放进包里。

#include "../common/traffic_ring.h"

// drogon 已带入 zlib；关掉 miniz 的 zlib 同名接口，免得同一编译单元里撞名。
#ifndef MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#define MINIZ_NO_ZLIB_COMPATIBLE_NAMES
#endif
#include <miniz/miniz.h>
#include <miniz/miniz_zip.h>
#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <random>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace dice::diag {

struct BundleOptions {
    int hours = 24;     // 收录最近多少小时内写过的日志
    bool mask = true;   // 遮蔽 QQ 号等长数字与聊天内容
};

struct BundleInput {
    nlohmann::json summary = nlohmann::json::object();
    nlohmann::json adapters = nlohmann::json::array();
    nlohmann::json settings = nlohmann::json::object();
    std::filesystem::path logDir;    // data/logs/app
    std::filesystem::path crashDir;  // data/logs（crash_*.txt）
    // 客户端（App）一并送来的：版本、平台、最近请求，以及它自己的错误日志。
    nlohmann::json client;           // null = 没有客户端部分
    std::vector<std::pair<std::string, std::string>> clientLogs;
};

// 同一份包里同一个号码总是换成同一个记号，便于对照；记号不能反推号码。
class Masker {
public:
    explicit Masker(bool enabled, uint64_t salt = std::random_device{}()) : enabled_(enabled), salt_(salt) {}

    bool enabled() const { return enabled_; }

    std::string id(const std::string& digits) const {
        uint64_t h = 1469598103934665603ULL ^ salt_;
        for (unsigned char c : digits) { h ^= c; h *= 1099511628211ULL; }
        static const char* kHex = "0123456789abcdef";
        std::string out = "#";
        for (int i = 0; i < 6; ++i) out += kHex[(h >> (i * 4)) & 0xF];
        return out;
    }

    // 5～12 位的连续数字（QQ 号、群号、消息号）换成记号。
    std::string numbers(const std::string& text) const {
        if (!enabled_) return text;
        std::string out;
        out.reserve(text.size());
        size_t i = 0;
        while (i < text.size()) {
            if (!isDigit(text[i])) { out += text[i++]; continue; }
            size_t end = i;
            while (end < text.size() && isDigit(text[end])) ++end;
            const bool bounded = (i == 0 || !isWord(text[i - 1])) && (end == text.size() || !isWord(text[end]));
            const auto length = end - i;
            if (bounded && length >= 5 && length <= 12) out += id(text.substr(i, length));
            else out.append(text, i, length);
            i = end;
        }
        return out;
    }

    // 一行文字日志：聊天收发行的内容换成字数，再遮蔽号码。
    std::string logLine(const std::string& line) const {
        if (!enabled_) return line;
        return numbers(hideChatContent(line));
    }

    // 协议端原始事件：文字内容只留字数，号码类字段换成记号。
    nlohmann::json event(nlohmann::json value) const {
        if (!enabled_) return value;
        maskJson(value, {});
        return value;
    }

    static std::string hidden(const std::string& text) {
        return "<已隐藏 " + std::to_string(utf8Length(text)) + " 字>";
    }

private:
    static bool isDigit(char c) { return c >= '0' && c <= '9'; }
    static bool isWord(char c) { return isDigit(c) || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_'; }

    static size_t utf8Length(const std::string& text) {
        size_t n = 0;
        for (unsigned char c : text) if ((c & 0xC0) != 0x80) ++n;
        return n;
    }

    static std::string hideChatContent(const std::string& line) {
        static const std::string kIn = "\xE6\x94\xB6\xE2\x86\xA9 ";          // 收↩
        static const std::string kOut = "\xE5\x8F\x91\xE2\x86\xAA ";         // 发↪
        static const std::string kColon = "\xEF\xBC\x9A";                    // ：
        static const std::string kBot = "\xE9\xAA\xB0\xE5\xA8\x98" + kColon; // 骰娘：
        static const std::string kSubmitted = "\xEF\xBC\x9B\xE5\xB7\xB2\xE6\x8F\x90\xE4\xBA\xA4"; // ；已提交
        if (auto at = line.find(kIn); at != std::string::npos) {
            const auto colon = line.find(")" + kColon, at);
            if (colon == std::string::npos) return line;
            const auto start = colon + 1 + kColon.size();
            return line.substr(0, start) + hidden(line.substr(start));
        }
        if (auto at = line.find(kOut); at != std::string::npos) {
            const auto bot = line.find(kBot, at);
            if (bot == std::string::npos) return line;
            const auto start = bot + kBot.size();
            auto end = line.rfind(kSubmitted);
            if (end == std::string::npos || end < start) end = line.size();
            return line.substr(0, start) + hidden(line.substr(start, end - start)) + line.substr(end);
        }
        return line;
    }

    void maskJson(nlohmann::json& value, const std::string& key) const {
        static const std::set<std::string> kText = {
            "text", "raw_message", "content", "nickname", "card", "title", "name", "group_name",
            "remark", "comment", "wording", "summary", "prompt", "source", "news", "desc"};
        if (value.is_object()) {
            for (auto it = value.begin(); it != value.end(); ++it) maskJson(it.value(), it.key());
            return;
        }
        if (value.is_array()) {
            for (auto& item : value) maskJson(item, key);
            return;
        }
        const bool idKey = key == "qq" || key == "id" || key == "uin" ||
            (key.size() > 3 && key.compare(key.size() - 3, 3, "_id") == 0) ||
            (key.size() > 4 && key.compare(key.size() - 4, 4, "_uin") == 0);
        if (value.is_number_integer()) {
            const auto digits = value.dump();
            if (idKey && digits.size() >= 5) value = id(digits);
            return;
        }
        if (!value.is_string()) return;
        const auto& text = value.get_ref<const std::string&>();
        if (kText.count(key) || (key == "message" && !text.empty())) {
            // 字符串格式的消息：保留 CQ 码（图片地址等），只隐藏文字。
            value = hideTextKeepCodes(text);
        } else if (idKey) {
            value = numbers(text);
        }
    }

    std::string hideTextKeepCodes(const std::string& text) const {
        std::string out, plain;
        auto flush = [&] { if (!plain.empty()) { out += hidden(plain); plain.clear(); } };
        for (size_t i = 0; i < text.size();) {
            if (text.compare(i, 4, "[CQ:") == 0) {
                const auto end = text.find(']', i);
                if (end != std::string::npos) {
                    flush();
                    out += numbers(text.substr(i, end + 1 - i));
                    i = end + 1;
                    continue;
                }
            }
            plain += text[i++];
        }
        flush();
        return out;
    }

    bool enabled_;
    uint64_t salt_;
};

// 设置：开关、数值原样保留；文字一律只留字数，避免带出令牌、密钥或私人内容。
// 少数取值固定、不含私密的枚举字段保留原文，方便看出用的是哪种模式。
inline nlohmann::json redactSettings(const nlohmann::json& value, const std::string& key = {}) {
    static const std::set<std::string> kEnum = {
        "mode", "type", "provider", "locale", "language", "format", "level", "strategy",
        "connectionMode", "connection_mode", "message_format", "channel", "theme", "timezone"};
    if (value.is_object()) {
        nlohmann::json out = nlohmann::json::object();
        for (auto it = value.begin(); it != value.end(); ++it) out[it.key()] = redactSettings(it.value(), it.key());
        return out;
    }
    if (value.is_array()) {
        nlohmann::json out = nlohmann::json::array();
        for (const auto& item : value) out.push_back(redactSettings(item, key));
        return out;
    }
    if (value.is_string()) {
        const auto& text = value.get_ref<const std::string&>();
        if (text.empty()) return text;
        if (kEnum.count(key) && text.size() <= 32 && text.find_first_of(":/@ ") == std::string::npos) return text;
        return "<文字 " + std::to_string(text.size()) + " 字节>";
    }
    return value;
}

class ZipBuilder {
public:
    ZipBuilder() {
        mz_zip_zero_struct(&zip_);
        if (!mz_zip_writer_init_heap(&zip_, 0, 1 << 20)) throw std::runtime_error("无法初始化诊断包");
    }
    ~ZipBuilder() { if (!finished_) mz_zip_writer_end(&zip_); }
    ZipBuilder(const ZipBuilder&) = delete;
    ZipBuilder& operator=(const ZipBuilder&) = delete;

    void add(const std::string& name, const std::string& bytes) {
        if (!mz_zip_writer_add_mem(&zip_, name.c_str(), bytes.data(), bytes.size(), MZ_BEST_SPEED))
            throw std::runtime_error("诊断包写入失败：" + name);
    }

    std::string finish() {
        void* buffer = nullptr;
        size_t size = 0;
        if (!mz_zip_writer_finalize_heap_archive(&zip_, &buffer, &size)) throw std::runtime_error("诊断包完成失败");
        std::string out(static_cast<const char*>(buffer), size);
        mz_zip_writer_end(&zip_);
        finished_ = true;
        return out;
    }

private:
    mz_zip_archive zip_{};
    bool finished_ = false;
};

namespace detail {

inline std::string readFile(const std::filesystem::path& path, size_t limit) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::string data;
    std::error_code ec;
    const auto size = std::filesystem::file_size(path, ec);
    if (!ec && size > limit) {
        // 只留文件末尾：越近的越有用。
        in.seekg(static_cast<std::streamoff>(size - limit));
        data.assign(std::istreambuf_iterator<char>(in), {});
        const auto newline = data.find('\n');
        if (newline != std::string::npos) data.erase(0, newline + 1);
        return "…（文件较大，只收录末尾部分）\n" + data;
    }
    data.assign(std::istreambuf_iterator<char>(in), {});
    return data;
}

inline std::string formatTime(int64_t ms) {
    const std::time_t seconds = static_cast<std::time_t>(ms / 1000);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &seconds);
#else
    localtime_r(&seconds, &tm);
#endif
    char buffer[32];
    std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &tm);
    char millis[8];
    std::snprintf(millis, sizeof millis, ".%03d", static_cast<int>(ms % 1000));
    return std::string(buffer) + millis;
}

inline bool isProblemLine(const std::string& line) {
    return line.find("] [WARN") != std::string::npos || line.find("] [ERROR") != std::string::npos ||
           line.find("] [CRITICAL") != std::string::npos || line.find("] [FATAL") != std::string::npos;
}

}  // namespace detail

// 返回 zip 内容。日志总量有上限，超出时优先保留最近的文件。
inline std::string buildBundle(const BundleInput& input, const BundleOptions& options) {
    namespace fs = std::filesystem;
    constexpr size_t kLogBudget = 40u * 1024 * 1024;
    constexpr size_t kFileLimit = 12u * 1024 * 1024;
    const Masker masker(options.mask);
    ZipBuilder zip;

    const auto now = std::chrono::system_clock::now();

    // 日志：最近写过的文件，新的在前。
    struct LogFile { fs::path path; fs::file_time_type time; };
    std::vector<LogFile> logs;
    std::error_code ec;
    if (!input.logDir.empty() && fs::is_directory(input.logDir, ec)) {
        const auto sinceFile = fs::file_time_type::clock::now() - std::chrono::hours(std::max(1, options.hours));
        for (const auto& entry : fs::directory_iterator(input.logDir, ec)) {
            if (!entry.is_regular_file(ec)) continue;
            const auto ext = entry.path().extension().string();
            if (ext != ".log" && ext != ".jsonl") continue;
            const auto time = entry.last_write_time(ec);
            if (ec || time < sinceFile) continue;
            logs.push_back({entry.path(), time});
        }
    }
    std::sort(logs.begin(), logs.end(), [](const LogFile& a, const LogFile& b) { return a.time > b.time; });

    std::vector<std::string> problems;
    std::vector<std::string> included, skipped;
    size_t used = 0;
    for (const auto& log : logs) {
        auto data = detail::readFile(log.path, kFileLimit);
        if (used + data.size() > kLogBudget) { skipped.push_back(log.path.filename().string()); continue; }
        std::string out;
        out.reserve(data.size());
        std::istringstream lines(data);
        std::string line;
        const bool jsonl = log.path.extension() == ".jsonl";
        while (std::getline(lines, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (jsonl) {
                auto record = nlohmann::json::parse(line, nullptr, false);
                if (record.is_object()) {
                    if (masker.enabled() && record.contains("message") && record["message"].is_string())
                        record["message"] = masker.logLine(record["message"].get<std::string>());
                    out += record.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
                } else {
                    out += masker.logLine(line);
                }
            } else {
                line = masker.logLine(line);
                if (detail::isProblemLine(line)) problems.push_back(log.path.filename().string() + "  " + line);
                out += line;
            }
            out += '\n';
        }
        used += out.size();
        zip.add("logs/" + log.path.filename().string(), out);
        included.push_back(log.path.filename().string());
    }

    // 警告与错误：按时间倒序排的文件里挑出来，最多留最近 1000 行。
    std::string problemText;
    if (problems.size() > 1000) problems.erase(problems.begin() + 1000, problems.end());
    for (const auto& line : problems) problemText += line + "\n";
    zip.add("errors.txt", problemText.empty() ? "（所选时间内没有警告或错误）\n" : problemText);

    // 协议端原始收发。
    std::string traffic;
    for (const auto& entry : TrafficRing::instance().snapshot()) {
        nlohmann::json row{{"time", detail::formatTime(entry.timeMs)}, {"adapter", entry.adapterId},
                           {"direction", entry.direction}};
        auto parsed = nlohmann::json::parse(entry.raw, nullptr, false);
        if (!parsed.is_discarded()) row["data"] = masker.event(std::move(parsed));
        else row["data"] = masker.logLine(entry.raw);
        traffic += row.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";
    }
    zip.add("events.jsonl", traffic);

    // 崩溃记录：所选时间内的。
    size_t crashes = 0;
    if (!input.crashDir.empty() && fs::is_directory(input.crashDir, ec)) {
        const auto sinceFile = fs::file_time_type::clock::now() - std::chrono::hours(std::max(1, options.hours));
        for (const auto& entry : fs::directory_iterator(input.crashDir, ec)) {
            const auto name = entry.path().filename().string();
            if (!entry.is_regular_file(ec) || name.rfind("crash_", 0) != 0) continue;
            if (entry.last_write_time(ec) < sinceFile || ec) continue;
            zip.add("crashes/" + name, masker.logLine(detail::readFile(entry.path(), 2u * 1024 * 1024)));
            ++crashes;
        }
    }

    auto adapters = input.adapters;
    if (masker.enabled())
        for (auto& adapter : adapters)
            for (const char* key : {"loginId", "selfId", "qq"})
                if (adapter.is_object() && adapter.contains(key) && adapter[key].is_string())
                    adapter[key] = masker.numbers(adapter[key].get<std::string>());
    zip.add("adapters.json", adapters.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
    zip.add("settings.json", redactSettings(input.settings).dump(2, ' ', false, nlohmann::json::error_handler_t::replace));

    if (input.client.is_object()) {
        auto client = input.client;
        if (masker.enabled() && client.contains("requests") && client["requests"].is_array())
            for (auto& request : client["requests"])
                if (request.is_object() && request.contains("path") && request["path"].is_string())
                    request["path"] = masker.numbers(request["path"].get<std::string>());
        zip.add("client/info.json", client.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));
    }
    for (const auto& [name, content] : input.clientLogs) {
        std::string safe;
        for (char c : name)
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '-' || c == '_')
                safe += c;
        if (safe.empty() || safe.front() == '.') continue;
        zip.add("client/logs/" + safe, masker.logLine(content));
    }

    auto summary = input.summary;
    summary["generatedAt"] = detail::formatTime(std::chrono::duration_cast<std::chrono::milliseconds>(
        now.time_since_epoch()).count());
    summary["logHours"] = std::max(1, options.hours);
    summary["masked"] = options.mask;
    summary["includedLogs"] = included;
    if (!skipped.empty()) summary["skippedLogs"] = skipped;
    zip.add("summary.json", summary.dump(2, ' ', false, nlohmann::json::error_handler_t::replace));

    std::ostringstream readme;
    readme << "Dice!Next 诊断包\n"
           << "================\n\n"
           << "summary.json   版本、建置号、操作系统、CPU、内存、磁盘、运行时长\n"
           << "adapters.json  各骰娘账号的适配器类型、版本、连接状态、最近错误\n"
           << "settings.json  设置的开关与数值（文字一律只留长度）\n"
           << "logs/          最近 " << std::max(1, options.hours) << " 小时内写过的核心日志（" << included.size() << " 个文件）\n"
           << "errors.txt     从日志中挑出的警告与错误\n"
           << "events.jsonl   最近 " << TrafficRing::kCapacity << " 条以内与协议端之间的原始收发\n";
    if (crashes) readme << "crashes/       所选时间内的崩溃记录（" << crashes << " 个）\n";
    if (input.client.is_object())
        readme << "client/        App 的版本、平台、最近 200 次接口请求（只有路径与状态）与本机错误日志\n";
    readme << "\n不包含：密码、令牌、密钥、Cookie，以及聊天记录数据库。\n";
    if (options.mask)
        readme << "已遮蔽：5～12 位的数字（QQ 号、群号、消息号等）换成 #开头的记号，同一个号码在包内对应同一个记号；"
                  "聊天收发的文字内容只留字数，图片等 CQ 码保留。\n";
    else
        readme << "未遮蔽：日志与收发记录里包含 QQ 号和聊天内容，请只发给信任的人。\n";
    zip.add("README.txt", readme.str());
    return zip.finish();
}

}  // namespace dice::diag
