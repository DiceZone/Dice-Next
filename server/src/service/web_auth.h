#pragma once

#include <string>
#include <unordered_map>
#include <mutex>
#include <random>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <system_error>
#include <sstream>
#include <iomanip>
#include <cctype>
#include <cstdint>
#include <limits>
#include <openssl/evp.h>
#include <openssl/rand.h>
#include <nlohmann/json.hpp>

namespace dice {

// Shared WebUI password plus browser sessions. A normal session is memory-only
// and expires with the browser; a trusted device is persisted for 30 days in
// config/webui_sessions.json so a program restart does not log it out.
// Third-party (SSO) logins carry the identity they were issued for and a fixed
// one-day lifetime; password sessions carry an empty identity (full access).
class WebAuth {
public:
    static WebAuth& instance() { static WebAuth a; return a; }

    // Cookies are scoped by host and path, not by TCP port. Derive a stable
    // per-installation name from the sessions file so two local instances on
    // different ports cannot overwrite each other's browser session. The port
    // is deliberately excluded: changing it must not invalidate trusted login.
    static std::string cookieNameForSessionsPath(const std::filesystem::path& sessionsPath) {
        if (sessionsPath.empty()) return "dice_session_default";

        std::error_code ec;
        std::filesystem::path normalized = std::filesystem::absolute(sessionsPath, ec);
        if (ec) {
            ec.clear();
            normalized = sessionsPath.lexically_normal();
        }
        // MSVC weakly_canonical can retain 8.3 aliases when the tail does not
        // exist, then expand them after the first session file is saved. Resolve
        // the nearest EXISTING ancestor and append the missing tail ourselves,
        // so the cookie name is identical before creation and after a restart.
        auto existing = normalized;
        std::filesystem::path tail;
        while (!existing.empty()) {
            ec.clear();
            const bool exists = std::filesystem::exists(existing, ec);
            if (ec) break;
            if (exists) {
                const auto canonical = std::filesystem::canonical(existing, ec);
                if (!ec) normalized = (tail.empty() ? canonical : canonical / tail).lexically_normal();
                break;
            }
            const auto parent = existing.parent_path();
            if (parent == existing) break;
            tail = tail.empty() ? existing.filename() : existing.filename() / tail;
            existing = parent;
        }

        const auto utf8 = normalized.generic_u8string();
        std::string material(utf8.begin(), utf8.end());
#ifdef _WIN32
        // Windows paths are case-insensitive. Keep the same cookie name if only
        // the spelling/case of the installation path changes between launches.
        for (char& c : material) {
            if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
        }
#endif

        unsigned char digest[EVP_MAX_MD_SIZE]{};
        unsigned int digestSize = 0;
        if (EVP_Digest(material.data(), material.size(), digest, &digestSize,
                       EVP_sha256(), nullptr) == 1 && digestSize >= 12) {
            std::ostringstream out;
            out << "dice_session_" << std::hex << std::setfill('0');
            for (size_t i = 0; i < 12; ++i)
                out << std::setw(2) << static_cast<unsigned int>(digest[i]);
            return out.str();
        }

        // OpenSSL failure is not expected, but cookie isolation must still be
        // deterministic rather than silently falling back to one shared name.
        std::uint64_t h64 = UINT64_C(14695981039346656037);
        std::uint32_t h32 = UINT32_C(2166136261);
        for (const unsigned char c : material) {
            h64 = (h64 ^ c) * UINT64_C(1099511628211);
            h32 = (h32 ^ c) * UINT32_C(16777619);
        }
        std::ostringstream out;
        out << "dice_session_" << std::hex << std::setfill('0')
            << std::setw(16) << h64 << std::setw(8) << h32;
        return out.str();
    }

    // New passwords are deliberately portable across keyboard layouts and
    // config tooling. Login remains unrestricted so legacy passwords continue
    // to work until the owner changes them.
    static bool isValidNewPassword(const std::string& password,
                                   bool allowEmpty = false) noexcept {
        if (password.empty()) return allowEmpty;
        if (password.size() < 8 || password.size() > 64) return false;
        bool hasUpper = false, hasLower = false, hasDigit = false, hasSpecial = false;
        for (const unsigned char c : password) {
            if (c < 0x21 || c > 0x7E) return false;
            if (c >= 'A' && c <= 'Z') hasUpper = true;
            else if (c >= 'a' && c <= 'z') hasLower = true;
            else if (c >= '0' && c <= '9') hasDigit = true;
            else hasSpecial = true;
        }
        return hasUpper && hasLower && hasDigit && hasSpecial;
    }

    // Login pages accept printable ASCII only, so they must learn beforehand
    // that the current password cannot be typed there. "yes": the stored text
    // contains other characters; "no": it does not; "unknown": only a hash is
    // stored and it has not been seen to satisfy the policy yet. `checked` is
    // checkedMark() of the hash that was.
    static const char* nonstandardPassword(const std::string& stored, const std::string& checked) noexcept {
        if (stored.empty()) return "no";
        if (stored.rfind("pbkdf2$", 0) != 0) {
            for (const unsigned char c : stored)
                if (c < 0x20 || c > 0x7E) return "yes";
            return "no";
        }
        return checked == checkedMark(stored) ? "no" : "unknown";
    }
    static std::string checkedMark(const std::string& stored) {
        return stored.size() > 12 ? stored.substr(stored.size() - 12) : std::string();
    }

    void configure(const std::string& password, const std::filesystem::path& sessionsPath,
                   const std::string& apiKey = std::string()) {
        std::lock_guard<std::mutex> lk(m_);
        password_ = password;
        apiKey_ = apiKey;
        sessionsPath_ = sessionsPath;
        sessionCookieName_ = cookieNameForSessionsPath(sessionsPath_);
        tokens_.clear();
        loadTrustedLocked();
    }
    void setPassword(const std::string& password) {
        std::lock_guard<std::mutex> lk(m_);
        password_ = hashPassword(password); tokens_.clear(); saveTrustedLocked();
    }
    bool hasPassword() const { std::lock_guard<std::mutex> lk(m_); return !password_.empty(); }
    bool checkPassword(const std::string& pw) const { std::lock_guard<std::mutex> lk(m_); return !password_.empty() && verifyPassword(password_, pw); }

    std::string issueToken(bool trustDevice = false, bool* trustedPersisted = nullptr) {
        std::lock_guard<std::mutex> lk(m_);
        const std::string token = randomToken();
        tokens_[token] = Session{trustDevice ? std::time(nullptr) + 30 * 24 * 3600 : 0, nlohmann::json::object()};
        const bool persisted = !trustDevice || saveTrustedLocked();
        if (!persisted) tokens_.erase(token);
        if (trustedPersisted) *trustedPersisted = persisted;
        return token;
    }
    /// 第三方登录的会话：固定有效期（不随浏览器关闭失效，也不能续期），带登录身份。
    std::string issueIdentityToken(const nlohmann::json& identity, int lifetimeSeconds, bool* persisted = nullptr) {
        std::lock_guard<std::mutex> lk(m_);
        const std::string token = randomToken();
        tokens_[token] = Session{std::time(nullptr) + lifetimeSeconds, identity.is_object() ? identity : nlohmann::json::object()};
        const bool saved = saveTrustedLocked();
        if (!saved) tokens_.erase(token);
        if (persisted) *persisted = saved;
        return token;
    }
    bool validToken(const std::string& token) const {
        std::lock_guard<std::mutex> lk(m_);
        if (password_.empty()) return false;   // 未设口令 = 无有效会话（前端走 setup 流程）
        const auto it = tokens_.find(token);
        return it != tokens_.end() && (it->second.expires == 0 || it->second.expires > std::time(nullptr));
    }
    /// 会话的登录身份；口令会话为空对象。
    nlohmann::json identityOf(const std::string& token) const {
        std::lock_guard<std::mutex> lk(m_);
        const auto it = tokens_.find(token);
        return it == tokens_.end() ? nlohmann::json::object() : it->second.identity;
    }
    /// 撤销符合条件的会话（解除第三方绑定、身份失去权限时用）。返回撤销数量。
    template <typename Predicate>
    int revokeWhere(Predicate predicate) {
        std::lock_guard<std::mutex> lk(m_);
        int removed = 0;
        for (auto it = tokens_.begin(); it != tokens_.end();) {
            if (predicate(it->second.identity)) { it = tokens_.erase(it); ++removed; }
            else ++it;
        }
        if (removed) saveTrustedLocked();
        return removed;
    }
    std::string sessionCookieName() const {
        std::lock_guard<std::mutex> lk(m_);
        return sessionCookieName_;
    }
    // Remaining lifetime for a persisted trusted-device token. A return value
    // of zero means a browser-session token (or an invalid/expired token).
    int persistentSecondsRemaining(const std::string& token) const {
        std::lock_guard<std::mutex> lk(m_);
        const auto it = tokens_.find(token);
        const auto now = std::time(nullptr);
        if (it == tokens_.end() || it->second.expires <= now) return 0;
        const auto remaining = it->second.expires - now;
        const auto limit = static_cast<std::time_t>((std::numeric_limits<int>::max)());
        return static_cast<int>(remaining > limit ? limit : remaining);
    }
    /// X-API-Key 校验（服务间/脚本调用凭据，与 server/api_key 常量时间比较）。
    bool checkApiKey(const std::string& key) const {
        std::lock_guard<std::mutex> lk(m_);
        if (apiKey_.empty() || apiKey_.size() != key.size()) return false;
        unsigned char diff = 0;
        for (size_t i = 0; i < apiKey_.size(); ++i)
            diff |= static_cast<unsigned char>(apiKey_[i]) ^ static_cast<unsigned char>(key[i]);
        return diff == 0;
    }
    void revoke(const std::string& token) {
        std::lock_guard<std::mutex> lk(m_); tokens_.erase(token); saveTrustedLocked();
    }

    /// PBKDF2-SHA256 加盐哈希（格式 pbkdf2$salt$hash）。空口令原样返回（=未设置）。
    static std::string hashPassword(const std::string& pw) {
        if (pw.empty()) return pw;
        unsigned char salt[16];
        if (RAND_bytes(salt, sizeof(salt)) != 1) return pw;   // 随机源故障时退回明文（等价旧行为）
        unsigned char out[32];
        PKCS5_PBKDF2_HMAC(pw.c_str(), static_cast<int>(pw.size()), salt, sizeof(salt),
                          120000, EVP_sha256(), sizeof(out), out);
        std::ostringstream s; s << "pbkdf2$";
        auto hex = [&s](const unsigned char* b, size_t n) {
            for (size_t i = 0; i < n; ++i) s << std::hex << std::setw(2) << std::setfill('0') << static_cast<int>(b[i]);
        };
        hex(salt, sizeof(salt)); s << '$'; hex(out, sizeof(out));
        return s.str();
    }
    /// 校验口令：新格式哈希 + 旧明文兼容（迁移期）。
    static bool verifyPassword(const std::string& stored, const std::string& pw) {
        if (stored.empty()) return pw.empty();
        if (stored.rfind("pbkdf2$", 0) != 0) return pw == stored;   // 旧明文（尚未升级）
        // hashPassword() emits exactly: pbkdf2$<32 hex salt>$<64 hex digest>.
        const size_t separator = stored.find('$', 7);
        if (separator == std::string::npos || stored.find('$', separator + 1) != std::string::npos) return false;
        const std::string saltHex = stored.substr(7, separator - 7);
        const std::string hashHex = stored.substr(separator + 1);
        if (saltHex.size() != 32 || hashHex.size() != 64) return false;
        auto unhex = [](const std::string& h, std::string& b) {
            b.clear();
            b.reserve(h.size() / 2);
            for (size_t i = 0; i + 1 < h.size(); i += 2) {
                const auto hi = static_cast<unsigned char>(h[i]);
                const auto lo = static_cast<unsigned char>(h[i + 1]);
                if (!std::isxdigit(hi) || !std::isxdigit(lo)) return false;
                unsigned int value = 0;
                std::istringstream ss(h.substr(i, 2));
                ss >> std::hex >> value;
                if (ss.fail()) return false;
                b += static_cast<char>(value);
            }
            return true;
        };
        std::string salt;
        std::string hash;
        if (!unhex(saltHex, salt) || !unhex(hashHex, hash) || salt.size() != 16 || hash.size() != 32) return false;
        unsigned char out[32];
        PKCS5_PBKDF2_HMAC(pw.c_str(), static_cast<int>(pw.size()),
                          reinterpret_cast<const unsigned char*>(salt.data()), static_cast<int>(salt.size()),
                          120000, EVP_sha256(), sizeof(out), out);
        unsigned char diff = 0;
        for (size_t i = 0; i < sizeof(out); ++i) diff |= out[i] ^ static_cast<unsigned char>(hash[i]);
        return diff == 0;
    }

private:
    struct Session {
        std::time_t expires = 0;          // 0 = browser session only
        nlohmann::json identity = nlohmann::json::object();
    };
    static std::string randomToken() {
        static const char* hex = "0123456789abcdef";
        std::random_device rd; std::mt19937_64 g(rd() ^ (uint64_t)std::random_device{}() << 1);
        std::string s; s.reserve(40); for (int i = 0; i < 40; ++i) s += hex[g() & 0xF]; return s;
    }
    void loadTrustedLocked() {
        if (sessionsPath_.empty()) return;
        try {
            std::ifstream in(sessionsPath_, std::ios::binary);
            if (!in) return;
            nlohmann::json j; in >> j;
            const auto now = std::time(nullptr);
            for (const auto& item : j.value("trusted", nlohmann::json::array())) {
                const std::string token = item.value("token", std::string());
                const std::time_t expires = item.value("expires_at", std::time_t(0));
                auto identity = item.value("identity", nlohmann::json::object());
                if (!identity.is_object()) identity = nlohmann::json::object();
                if (!token.empty() && expires > now) tokens_[token] = Session{expires, identity};
            }
            // Prune expired entries after loading. This writes atomically, so a
            // crash or abrupt restart cannot leave a truncated sessions file.
            saveTrustedLocked();
        } catch (...) {}
    }
    bool saveTrustedLocked() const {
        if (sessionsPath_.empty()) return true;
        try {
            nlohmann::json trusted = nlohmann::json::array(); const auto now = std::time(nullptr);
            for (const auto& [token, session] : tokens_) {
                if (session.expires <= now) continue;
                nlohmann::json item{{"token", token}, {"expires_at", session.expires}};
                if (!session.identity.empty()) item["identity"] = session.identity;
                trusted.push_back(std::move(item));
            }
            std::error_code ec;
            if (!sessionsPath_.parent_path().empty()) std::filesystem::create_directories(sessionsPath_.parent_path(), ec);
            if (ec) return false;
            const auto tempPath = sessionsPath_.string() + ".tmp";
            {
                std::ofstream out(tempPath, std::ios::binary | std::ios::trunc);
                if (!out) return false;
                out << nlohmann::json{{"trusted", trusted}}.dump(2) << '\n';
                out.flush();
                if (!out) return false;
            }
            std::filesystem::remove(sessionsPath_, ec); ec.clear();
            std::filesystem::rename(tempPath, sessionsPath_, ec);
            if (ec) { std::filesystem::remove(tempPath, ec); return false; }
            return true;
        } catch (...) { return false; }
    }
    mutable std::mutex m_;
    std::string password_;
    std::string apiKey_;
    std::filesystem::path sessionsPath_;
    std::string sessionCookieName_ = "dice_session_default";
    std::unordered_map<std::string, Session> tokens_;
};

} // namespace dice
