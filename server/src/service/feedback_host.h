#pragma once
// ─── Dice!Next — 官方反馈附带的主机信息与日志 ─────────────────────
// 反馈常由玩家用「.fb dev」发起，骰主不会逐条过目，因此这里只取排查问题需要的
// 内容：硬件与占用、适配器状态、近期的警告与错误，以及启动、配置、更新等系统行。
// 聊天收发、指令处理和面板操作一律不收；号码、公网 IP 和用户目录名换成记号。

#include "diagnostics_bundle.h"
#include "../platform/system_info.h"

#include <cstdio>
#include <deque>
#include <iterator>

namespace dice::feedback {

inline constexpr size_t kLogBytes = 200 * 1024;

namespace hostdetail {

inline std::string clip(std::string text, size_t max) {
    if (text.size() <= max) return text;
    max -= 3;  // 「…」占 3 字节
    while (max && (static_cast<unsigned char>(text[max]) & 0xc0) == 0x80) --max;
    return text.substr(0, max) + "…";
}

inline std::string gigabytes(double usedMB, double totalMB) {
    char out[64];
    std::snprintf(out, sizeof out, "%.1f / %.1f GB", usedMB / 1024, totalMB / 1024);
    return out;
}

// 公网 IPv4 换成记号；本机与内网地址不能定位到人，留着便于看出连的是哪里。
inline std::string hideAddresses(const std::string& text) {
    const auto digit = [](char c) { return c >= '0' && c <= '9'; };
    std::string out;
    for (size_t i = 0; i < text.size();) {
        if (!digit(text[i]) || (i && (digit(text[i - 1]) || text[i - 1] == '.'))) { out += text[i++]; continue; }
        int part[4] = {};
        size_t at = i;
        int n = 0;
        for (; n < 4; ++n) {
            if (n && (at >= text.size() || text[at++] != '.')) break;
            const size_t from = at;
            while (at < text.size() && digit(text[at]) && at - from < 3) part[n] = part[n] * 10 + (text[at++] - '0');
            if (at == from || part[n] > 255) break;
        }
        const bool address = n == 4 && (at == text.size() || (!digit(text[at]) &&
            !(text[at] == '.' && at + 1 < text.size() && digit(text[at + 1]))));
        const bool local = part[0] == 0 || part[0] == 10 || part[0] == 127 || (part[0] == 192 && part[1] == 168) ||
                           (part[0] == 172 && part[1] >= 16 && part[1] < 32);
        if (address && !local) { out += "[IP]"; i = at; }
        else out += text[i++];
    }
    return out;
}

// 用户目录名常是真名。
inline std::string hideHome(std::string text) {
    for (const std::string prefix : {":\\Users\\", ":\\\\Users\\\\", ":/Users/", "/home/", "/Users/"}) {
        for (size_t at = 0; (at = text.find(prefix, at)) != std::string::npos;) {
            at += prefix.size();
            auto end = text.find_first_of("/\\ \t\"'」", at);
            if (end == std::string::npos) end = text.size();
            text.replace(at, end - at, "~");
        }
    }
    return text;
}

// 时间戳之后的部分：「[级别] [模块] 内容」。
inline std::string afterTime(const std::string& line) {
    const auto at = line.find("] [");
    return at == std::string::npos ? line : line.substr(at + 2);
}

inline bool wanted(const std::string& line) {
    if (diag::detail::isProblemLine(line)) return true;
    const auto rest = afterTime(line);
    for (const char* module : {"系统", "配置", "数据库", "日志", "内置登录", "云心跳", "自动更新", "规则包"})
        for (const char* level : {"[INFO] [", "[SUCCESS] ["})
            if (rest.starts_with(std::string(level) + module + "]")) return true;
    return false;
}

}  // namespace hostdetail

inline nlohmann::json hostEnvironment(const sysinfo::SysInfo& info, int64_t uptimeSeconds) {
    using namespace hostdetail;
    nlohmann::json out = nlohmann::json::object();
    if (info.os != "Unknown") out["osVersion"] = clip(info.os, 160);
    if (!info.cpuModel.empty() || info.cpuCores > 0) {
        auto cpu = info.cpuModel;
        if (info.cpuCores > 0) cpu += (cpu.empty() ? "" : " · ") + std::to_string(info.cpuCores) + " 线程";
        if (info.cpuLoadPct >= 0) cpu += " · " + std::to_string(static_cast<int>(info.cpuLoadPct + 0.5)) + "%";
        out["cpu"] = clip(cpu, 160);
    }
    if (info.memTotalMB)
        out["memory"] = gigabytes(static_cast<double>(info.memUsedMB), static_cast<double>(info.memTotalMB));
    if (info.procMemMB) out["process"] = std::to_string(info.procMemMB) + " MB";
    if (!info.disks.empty() && info.disks.front().totalBytes)
        out["disk"] = gigabytes(info.disks.front().usedBytes / 1048576.0, info.disks.front().totalBytes / 1048576.0);
    if (uptimeSeconds >= 0)
        out["uptime"] = std::to_string(uptimeSeconds / 86400) + " 天 " + std::to_string(uptimeSeconds / 3600 % 24) +
                        " 小时 " + std::to_string(uptimeSeconds / 60 % 60) + " 分";
    return out;
}

// 近期日志，按时间先后；超出上限时留最近的部分。
inline std::string recentLogs(const std::filesystem::path& logDir, const std::filesystem::path& crashDir,
                              size_t limit = kLogBytes) {
    namespace fs = std::filesystem;
    using namespace hostdetail;
    struct File { fs::path path; fs::file_time_type time; };
    const auto newest = [](const fs::path& dir, auto&& accept) {
        std::vector<File> files;
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code each;
            if (!it->is_regular_file(each) || !accept(it->path())) continue;
            const auto time = it->last_write_time(each);
            if (!each && time > fs::file_time_type::clock::now() - std::chrono::hours(72))
                files.push_back({it->path(), time});
        }
        std::sort(files.begin(), files.end(), [](const File& a, const File& b) { return a.time > b.time; });
        return files;
    };
    const diag::Masker masker(true);
    const auto clean = [&](const std::string& line) {
        return clip(hideHome(hideAddresses(masker.logLine(line))), 1500);
    };

    std::string crash;
    const auto crashes = newest(crashDir, [](const fs::path& p) {
        return p.extension() == ".txt" && p.filename().u8string().starts_with(u8"crash_");
    });
    if (!crashes.empty()) {
        std::istringstream lines(diag::detail::readFile(crashes.front().path, 16 * 1024));
        crash = "===== 最近一次异常退出 =====\n";
        for (std::string line; std::getline(lines, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            crash += clean(line) + "\n";
        }
        crash += "\n";
    }
    crash = clip(crash, limit / 4);

    // 从最新的文件往回取，取够为止；断线重连一类的行会连续重复上千次，合并成一行。
    struct Entry { std::string text, key; int repeats; };
    std::deque<Entry> kept;
    size_t size = 0;
    const size_t budget = limit - crash.size();
    const auto logs = newest(logDir, [](const fs::path& p) { return p.extension() == ".log"; });
    for (size_t f = 0; f < logs.size() && f < 6 && size < budget; ++f) {
        std::istringstream lines(diag::detail::readFile(logs[f].path, 8u * 1024 * 1024));
        std::vector<Entry> entries;
        for (std::string line; std::getline(lines, line);) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (!wanted(line)) continue;
            auto text = clean(line);
            auto key = afterTime(text);
            if (!entries.empty() && entries.back().key == key) {
                entries.back().text = std::move(text);
                ++entries.back().repeats;
            } else entries.push_back({std::move(text), std::move(key), 1});
        }
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            if (it->repeats > 1) it->text += "（连续 " + std::to_string(it->repeats) + " 次，此为最后一次）";
            if (size + it->text.size() + 1 > budget) { size = budget; break; }
            size += it->text.size() + 1;
            kept.push_front(std::move(*it));
        }
    }
    std::string out = crash;
    for (const auto& entry : kept) out += entry.text + "\n";
    return out;
}

}  // namespace dice::feedback
