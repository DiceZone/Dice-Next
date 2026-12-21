#pragma once
// ─── Dice!Next — 最近的协议端原始收发（诊断包用）──────────────────
// 内存里保留最近几百条与协议端之间的原始 JSON，不落盘。用户遇到图片显示不出、
// 消息重复之类的问题时，导出诊断包就能直接看到平台当时送来了什么，不必先开
// 详细日志再重现一次。base64 内容只留长度，单条超长时截断。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

namespace dice::diag {

struct TrafficEntry {
    int64_t timeMs = 0;
    std::string adapterId;
    std::string direction;  // "in" | "out"
    std::string raw;
};

class TrafficRing {
public:
    static constexpr size_t kCapacity = 600;
    static constexpr size_t kEntryLimit = 16 * 1024;

    static TrafficRing& instance() { static TrafficRing ring; return ring; }

    void add(const std::string& adapterId, const char* direction, const std::string& raw) {
        TrafficEntry entry;
        entry.timeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        entry.adapterId = adapterId;
        entry.direction = direction;
        entry.raw = shrink(raw);
        std::lock_guard lock(mutex_);
        if (entries_.size() >= kCapacity) entries_.pop_front();
        entries_.push_back(std::move(entry));
    }

    std::vector<TrafficEntry> snapshot() const {
        std::lock_guard lock(mutex_);
        return {entries_.begin(), entries_.end()};
    }

    void clear() {
        std::lock_guard lock(mutex_);
        entries_.clear();
    }

    // base64 数据只保留长度；整体超过上限时截断并注明原长度。
    static std::string shrink(const std::string& raw) {
        static const std::string kMark = "base64://";
        std::string out;
        out.reserve(std::min(raw.size(), kEntryLimit + 64));
        size_t i = 0;
        while (i < raw.size()) {
            const auto at = raw.find(kMark, i);
            if (at == std::string::npos) { out.append(raw, i, std::string::npos); break; }
            out.append(raw, i, at + kMark.size() - i);
            size_t end = at + kMark.size();
            while (end < raw.size() && isBase64(raw[end])) ++end;
            const auto length = end - (at + kMark.size());
            if (length > 0) out += "<" + std::to_string(length) + " base64 chars>";
            i = end;
        }
        if (out.size() > kEntryLimit) {
            const auto total = out.size();
            out.resize(kEntryLimit);
            out += "…<truncated, " + std::to_string(total) + " bytes>";
        }
        return out;
    }

private:
    static bool isBase64(char c) {
        return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
               c == '+' || c == '/' || c == '=' || c == '\\';
    }

    mutable std::mutex mutex_;
    std::deque<TrafficEntry> entries_;
};

}  // namespace dice::diag
