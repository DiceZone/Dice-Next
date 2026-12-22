#pragma once

#include <atomic>
#include <cctype>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace dice::webui {

inline std::string toLowerCopy(std::string_view input) {
    std::string out;
    out.reserve(input.size());
    for (unsigned char c : input) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

inline bool isLoopbackIp(std::string_view ip) {
    return ip == "127.0.0.1" ||
           ip == "::1" ||
           ip == "0:0:0:0:0:0:0:1" ||
           ip.rfind("::ffff:127.", 0) == 0;
}

inline bool isLoopbackHost(std::string_view host) {
    const std::string lower = toLowerCopy(host);
    return lower == "127.0.0.1" ||
           lower == "localhost" ||
           lower == "::1" ||
           lower == "[::1]";
}

/// Normalize path prefix checks safely (handles repeated leading slashes).
inline std::string normalizePathForGate(std::string_view rawPath) {
    if (rawPath.empty()) return "/";
    size_t pos = 0;
    while (pos + 1 < rawPath.size() && rawPath[pos] == '/' && rawPath[pos + 1] == '/') {
        ++pos;
    }
    std::string out(rawPath.substr(pos));
    if (out.empty() || out[0] != '/') out.insert(out.begin(), '/');
    return out;
}

/// Non-panel routes used by bot protocols, shared media links, or MCP.
/// Disabling External WebUI must NOT break these routes.
inline bool isProtocolExemptPath(std::string_view rawPath) {
    const std::string path = normalizePathForGate(rawPath);
    if (path == "/qq-official/webhook" || path.rfind("/qq-official/webhook/", 0) == 0) {
        return true;
    }
    if (path == "/mcp" || path.rfind("/mcp/", 0) == 0) {
        return true;
    }
    if (path.rfind("/media/images/", 0) == 0) {
        return true;
    }
    if (path.rfind("/api/chat/images/", 0) == 0) {
        return true;
    }
    return false;
}

enum class ExternalDecision {
    Allow,
    DenyDisabled,
    DenySetupLocalOnly,
};

struct ExternalPolicyInput {
    bool allowExternal = true;
    bool localSetupOnly = false;
    bool hasPassword = false;
    bool isLoopback = false;
    std::string_view path;
};

inline ExternalDecision evaluateExternalAccess(const ExternalPolicyInput& in) {
    if (in.isLoopback) return ExternalDecision::Allow;
    if (isProtocolExemptPath(in.path)) return ExternalDecision::Allow;
    if (!in.allowExternal) return ExternalDecision::DenyDisabled;

    if (in.localSetupOnly && !in.hasPassword) {
        const std::string path = normalizePathForGate(in.path);
        // Allow external UI to query /api/auth/status so clients can show a structured state,
        // while blocking external password setup and panel entry until set locally.
        if (path == "/api/auth/status") return ExternalDecision::Allow;
        return ExternalDecision::DenySetupLocalOnly;
    }
    return ExternalDecision::Allow;
}

inline std::string disabledHtmlPage() {
    return "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
           "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
           "<title>Dice!Next — 外部访问已关闭</title>"
           "<style>body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;"
           "background:#f6f7f9;color:#252a37;font-family:system-ui,-apple-system,sans-serif;padding:24px}"
           ".card{max-width:420px;background:#fff;border:1px solid #e1e4ea;border-radius:12px;padding:28px;"
           "box-shadow:0 4px 16px rgba(0,0,0,.06)}h1{margin:0 0 10px;font-size:18px}"
           "p{margin:0;font-size:14px;line-height:1.6;color:#667085}</style></head><body>"
           "<div class=\"card\"><h1>外部 WebUI 访问已关闭</h1>"
           "<p>当前 Dice!Next 实例已关闭外部浏览器与管理 API 访问。如需从其他设备管理，请在本机 Dice!Next 客户端的「设置 → 网络与外部 WebUI 访问」中重新开启。</p>"
           "</div></body></html>";
}

inline std::string setupLocalOnlyHtmlPage() {
    return "<!doctype html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
           "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">"
           "<title>Dice!Next — 请先在本机设置管理密码</title>"
           "<style>body{margin:0;min-height:100vh;display:flex;align-items:center;justify-content:center;"
           "background:#f6f7f9;color:#252a37;font-family:system-ui,-apple-system,sans-serif;padding:24px}"
           ".card{max-width:420px;background:#fff;border:1px solid #e1e4ea;border-radius:12px;padding:28px;"
           "box-shadow:0 4px 16px rgba(0,0,0,.06)}h1{margin:0 0 10px;font-size:18px}"
           "p{margin:0;font-size:14px;line-height:1.6;color:#667085}</style></head><body>"
           "<div class=\"card\"><h1>请先在本机应用设置管理密码</h1>"
           "<p>当前 Dice!Next 实例尚未设置面板管理密码。出于安全考虑，请先在本机 Dice!Next 应用中完成首次密码设置，然后再从外部浏览器登录访问。</p>"
           "</div></body></html>";
}

/// Process-wide external WebUI gate + live external realtime stream registry.
class ExternalPanelAccess {
public:
    static ExternalPanelAccess& instance() {
        static ExternalPanelAccess s;
        return s;
    }

    bool allowExternal() const noexcept {
        return allowExternal_.load(std::memory_order_acquire);
    }

    bool localSetupOnly() const noexcept {
        return localSetupOnly_.load(std::memory_order_acquire);
    }

    void configure(bool allowExternal, bool localSetupOnly) {
        localSetupOnly_.store(localSetupOnly, std::memory_order_release);
        setAllowExternal(allowExternal);
    }

    /// Updates allowExternal immediately. When turned OFF, disconnects all
    /// currently open non-loopback realtime streams immediately.
    void setAllowExternal(bool allow) {
        const bool prev = allowExternal_.exchange(allow, std::memory_order_acq_rel);
        if (!allow && prev) {
            disconnectAllExternalStreams();
        } else if (!allow) {
            disconnectAllExternalStreams();
        }
    }

    uint64_t registerExternalStream(std::function<void()> closeCallback) {
        std::lock_guard<std::mutex> lk(mu_);
        const uint64_t id = ++nextId_;
        streams_[id] = std::move(closeCallback);
        return id;
    }

    void unregisterExternalStream(uint64_t id) {
        if (id == 0) return;
        std::lock_guard<std::mutex> lk(mu_);
        streams_.erase(id);
    }

    size_t activeExternalStreamCount() const {
        std::lock_guard<std::mutex> lk(mu_);
        return streams_.size();
    }

    void disconnectAllExternalStreams() {
        std::vector<std::function<void()>> closers;
        {
            std::lock_guard<std::mutex> lk(mu_);
            closers.reserve(streams_.size());
            for (auto& [id, fn] : streams_) {
                if (fn) closers.push_back(std::move(fn));
            }
            streams_.clear();
        }
        for (auto& closeFn : closers) {
            try {
                closeFn();
            } catch (...) {}
        }
    }

private:
    std::atomic<bool> allowExternal_{true};
    std::atomic<bool> localSetupOnly_{false};
    mutable std::mutex mu_;
    uint64_t nextId_{0};
    std::unordered_map<uint64_t, std::function<void()>> streams_;
};

} // namespace dice::webui
