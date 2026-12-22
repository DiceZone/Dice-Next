#include "feedback_service.h"
#include "../common/libcurl_http.h"
#include "../common/version.h"
#include <openssl/rand.h>
#include <sqlite3.h>
#ifndef _WIN32
#include <sys/stat.h>
#endif
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <ctime>
#include <mutex>
#include <stdexcept>
#include <unordered_map>

namespace dice::feedback {
namespace {
using J = Json;
using S = std::string;
using Epoch = std::int64_t;
Epoch now() {
    return std::time(nullptr);
}
S randomHex(int count) {
    unsigned char bytes[32];
    if (count > 32 || RAND_bytes(bytes, count) != 1)
        throw std::runtime_error("feedback entropy");
    S out;
    for (int i = 0; i < count; ++i) {
        out += "0123456789ABCDEF"[bytes[i] >> 4];
        out += "0123456789ABCDEF"[bytes[i] & 15];
    }
    return out;
}
S trim(const S& s) {
    const auto first = s.find_first_not_of(" \t\r\n");
    return first == S::npos ? S{} : s.substr(first, s.find_last_not_of(" \t\r\n") - first + 1);
}
S upper(S s) {
    for (char& c : s)
        if (c >= 'a' && c <= 'z')
            c -= 'a' - 'A';
    return s;
}
S take(S& s) {
    const auto p = s.find_first_of(" \t\r\n");
    auto out = upper(s.substr(0, p));
    s = p == S::npos ? "" : trim(s.substr(p));
    return out;
}
S str(const J& j, const char* key) {
    auto i = j.find(key);
    return i != j.end() && i->is_string() ? i->get<S>() : S{};
}
S preview(S text, size_t max = 96) {
    if (text.size() <= max)
        return text;
    while (max && (static_cast<unsigned char>(text[max]) & 0xc0) == 0x80)
        --max;
    return text.substr(0, max) + "…";
}
J error(const S& key) {
    return {{"error", key}};
}
bool validText(const S& body) {
    return !trim(body).empty() && body.size() <= 6000 && body.find('\0') == S::npos;
}
J message(const S& role, const S& text) {
    return {{"role", role}, {"text", text}, {"time", now()}};
}
S endpoint() {
    const auto* value = std::getenv("DICE_FEEDBACK_URL");
    S url = value && *value ? value : "https://feedback.dice.zone";
    while (!url.empty() && url.back() == '/')
        url.pop_back();
    return url;
}
J request(const S& path, const S& token, const S& key, const J& body) {
    const auto base = endpoint();
    http::Fetch req;
    req.allowHttp = base.starts_with("http://127.0.0.1:") || base.starts_with("http://localhost:");
    if (!base.starts_with("https://") && !req.allowHttp)
        return error("endpoint");
    req.url = base + path;
    req.headers = {{"Content-Type", "application/json"}, {"Authorization", "Bearer " + token}};
    if (!key.empty())
        req.headers.push_back({"X-Dice-Key", key});
    req.method = "POST";
    req.body = body.dump();
    req.followRedirects = false;
    req.timeoutSec = 10;
    req.connectTimeoutSec = 4;
    req.maxBytes = 1024 * 1024;
    auto response = http::fetch(req);
    if (!response.ok()) {
        const auto reason = J::parse(response.body, nullptr, false);
        const auto code = str(reason, "error");
        if (response.http == 409 && (code == "closed" || code == "duplicate" || code == "limit"))
            return error(code);
        if (response.http == 400 && code == "duplicate")
            return error("duplicate");
        // 服务器明确拒收（格式、大小、编号或凭证不对）时，重试不会有不同结果。
        if (response.http == 400 || response.http == 401 || response.http == 415)
            return error("invalid");
        if (response.http == 413)
            return error("size");
        if (response.http == 404)
            return error("missing");
        return error(response.http == 429 ? "rate" : "unavailable");
    }
    return J::parse(response.body, nullptr, false);
}
struct Statement {
    sqlite3_stmt* stmt{};
    Statement(sqlite3* db, const char* sql) {
        if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) != SQLITE_OK)
            throw std::runtime_error("feedback prepare");
    }
    ~Statement() { sqlite3_finalize(stmt); }
    void bind(int n, const S& value) {
        if (sqlite3_bind_text(stmt, n, value.data(), static_cast<int>(value.size()), SQLITE_TRANSIENT) != SQLITE_OK)
            throw std::runtime_error("feedback bind");
    }
    bool row() {
        const int rc = sqlite3_step(stmt);
        if (rc != SQLITE_DONE && rc != SQLITE_ROW)
            throw std::runtime_error("feedback storage");
        return rc == SQLITE_ROW;
    }
    J read() { return J::parse(reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0))); }
};
S keyOf(const Sender& s) {
    return J::array({s.platform, s.adapter, s.self, s.native.empty() ? s.uid : s.native}).dump();
}
J environment(const Sender& sender) {
#if defined(__ANDROID__)
    const char* os = "Android";
#elif defined(__APPLE__)
    const char* os = "macOS";
#elif defined(_WIN32)
    const char* os = "Windows";
#else
    const char* os = "Linux";
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    const char* arch = "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
    const char* arch = "x64";
#elif defined(__arm__) || defined(_M_ARM)
    const char* arch = "arm";
#else
    const char* arch = "other";
#endif
    return {
        {"core", versionString()},    {"build", std::to_string(buildNumber())},       {"os", os}, {"arch", arch},
        {"adapter", sender.platform}, {"adapterVersion", preview(sender.version, 64)}};
}
J view(const J& doc, bool detail = false) {
    J result = J::object();
    for (auto k : {"id", "title", "status", "created", "updated", "unread", "name", "uid", "group", "platform",
                   "adapter", "source", "sync", "linked", "category", "module", "version", "issue", "retryError"})
        if (doc.contains(k))
            result[k] = doc[k];
    if (detail)
        result["messages"] = doc["messages"];
    return result;
}
// 服务器的最终拒收：停止自动重试，等使用者看过原因后手动重试或删除。
bool finalRejection(const S& reason) {
    return reason == "invalid" || reason == "size" || reason == "missing" || reason == "duplicate";
}
// 附件以 Base64 计，解码后的总大小与服务器同为 3 MiB。
size_t decodedSize(const S& data) {
    size_t padding = 0;
    for (auto it = data.rbegin(); it != data.rend() && *it == '=' && padding < 2; ++it)
        ++padding;
    return data.size() / 4 * 3 - padding;
}
// The service accepts plain account ids only; anything else is left out rather than refused.
bool isAccount(const S& id) {
    return !id.empty() && id.size() <= 64 &&
           id.find_first_not_of("0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz_.:@-") == S::npos;
}
bool isTicket(const S& id) {
    return id.size() >= 7 && (id[0] == 'D' || id[0] == 'M') &&
           id.find_first_not_of("0123456789ABCDEF", 1) == S::npos;
}
} // namespace

struct Center::Impl {
    sqlite3* db{};
    std::mutex mutex;
    Notify notify;
    Transport transport;
    Host host;
    bool enabled = true;
    struct Draft {
        S code, body;
        Epoch expires;
    };
    std::unordered_map<S, Draft> drafts;
    ~Impl() {
        if (db)
            sqlite3_close(db);
    }

    // The host functions read adapters, configuration and files: never call them holding the mutex.
    std::vector<Bot> bots() const {
        try {
            return host.bots ? host.bots() : std::vector<Bot>{};
        } catch (...) {
            return {};
        }
    }
    // The bot named by the adapter, else the preferred one. The id is empty when there is none.
    Bot bot(const S& adapter) const {
        const auto all = bots();
        for (auto& b : all)
            if (!adapter.empty() && b.id == adapter)
                return b;
        return all.empty() ? Bot{} : all.front();
    }
    struct Report {
        Bot bot;
        J environment = J::object();
        S logs;
    };
    Report report(const S& adapter, bool diagnostics) const {
        Report out{bot(adapter)};
        if (!diagnostics)
            return out;
        // A missing reading must not keep the report from being sent.
        try {
            if (host.environment)
                out.environment = host.environment(out.bot.id);
        } catch (...) {
        }
        try {
            if (host.logs)
                out.logs = host.logs();
        } catch (...) {
        }
        return out;
    }

    J get(const S& id) {
        Statement q(db, "SELECT doc FROM feedback WHERE id=?");
        q.bind(1, id);
        return q.row() ? q.read() : J{};
    }
    void save(const J& doc, Epoch due = 0) {
        Statement q(db, "INSERT INTO feedback(id,owner,updated,due,doc) VALUES(?,?,?,?,?) "
                        "ON CONFLICT(id) DO UPDATE SET updated=excluded.updated,due=excluded.due,doc=excluded.doc");
        q.bind(1, str(doc, "id"));
        q.bind(2, str(doc, "owner"));
        sqlite3_bind_int64(q.stmt, 3, doc.at("updated").get<Epoch>());
        sqlite3_bind_int64(q.stmt, 4, due);
        q.bind(5, doc.dump());
        q.row();
    }
    J list(const S& owner, int page = 0) {
        const bool panel = owner == "panel";
        Statement q(
            db,
            panel ? "SELECT doc FROM feedback WHERE owner='panel' OR id LIKE 'M%' ORDER BY updated DESC,rowid DESC "
                    "LIMIT 101 OFFSET ?2"
                  : "SELECT doc FROM feedback WHERE owner=?1 ORDER BY updated DESC,rowid DESC LIMIT 11 OFFSET ?2");
        if (!panel)
            q.bind(1, owner);
        int size = panel ? 100 : 10;
        sqlite3_bind_int(q.stmt, 2, page * size);
        J items = J::array();
        bool more = false;
        while (q.row()) {
            if (items.size() == static_cast<size_t>(size)) {
                more = true;
                break;
            }
            items.push_back(view(q.read()));
        }
        J pageResult = {{"items", items}, {"more", more}, {"enabled", enabled}};
        if (panel)
            pageResult["environment"] = environment({});
        return pageResult;
    }
    J create(const Sender& s, bool dev, const S& text, const J& options = J::object(),
             const Report& via = {}) {
        if (!validText(text))
            return error("invalid");
        if (dev && !enabled)
            return error("disabled");
        const bool panel = s.uid.empty();
        if (panel) {
            for (auto field : {"contact", "title", "module", "category"}) {
                if (!options.contains(field))
                    continue;
                auto value = str(options, field);
                if (!options[field].is_string() || value.find('\0') != S::npos ||
                    value.size() > (S(field) == "module" ? 80u : 240u))
                    return error("invalid");
            }
            if (options.contains("category") && options["category"] != "bug" && options["category"] != "idea" &&
                options["category"] != "other")
                return error("invalid");
            if (auto files = options.find("attachments"); files != options.end()) {
                if (!files->is_array() || files->size() > 5)
                    return error("size");
                size_t decoded = 0;
                for (auto& file : *files) {
                    if (!file.is_object() || file.size() != 3 || str(file, "name").empty() ||
                        str(file, "name").size() > 160)
                        return error("invalid");
                    const auto type = str(file, "type");
                    if (type != "text/plain" && type != "image/png" && type != "image/jpeg" &&
                        type != "application/json")
                        return error("invalid");
                    const auto contents = str(file, "data");
                    if (contents.empty() || contents.size() % 4)
                        return error("invalid");
                    decoded += decodedSize(contents);
                }
                if (decoded > 3 * 1024 * 1024)
                    return error("size");
            }
        }
        S owner = panel ? "panel" : keyOf(s);
        Statement recent(db,
                         "SELECT doc FROM feedback WHERE owner=? AND updated>=? ORDER BY updated DESC LIMIT 100");
        recent.bind(1, owner);
        sqlite3_bind_int64(recent.stmt, 2, now() - 600);
        int count = 0;
        while (recent.row()) {
            auto other = recent.read();
            if (other.value("created", Epoch{}) < now() - 600)
                continue;
            if ((str(other, "id")[0] == 'D') == dev && str(other["messages"][0], "text") == text)
                return error("duplicate");
            ++count;
        }
        if (count >= (panel ? 20 : 5))
            return error("rate");
        S id;
        do {
            id = (dev ? "D" : "M") + randomHex(dev ? 6 : 4);
        } while (!get(id).is_null());
        auto title = trim(str(options, "title"));
        if (title.empty())
            title = preview(text);
        J d = {{"id", id},
               {"owner", owner},
               {"title", preview(title, 240)},
               {"created", now()},
               {"updated", now()},
               {"status", "open"},
               {"unread", !dev},
               {"messages", J::array({message("user", text)})}};
        if (!panel) {
            d.update(J{{"platform", s.platform}, {"adapter", s.adapter}, {"self", s.self}, {"uid", s.uid}});
            if (!dev)
                d.update(J{{"group", s.group}, {"name", s.name}});
        }
        if (dev) {
            // Only explicitly selected fields cross the network. Never serialize the local document.
            auto env = environment(s);
            env.update(via.environment);
            J form = {{"id", id},          {"title", d["title"]}, {"text", text},
                      {"category", "bug"}, {"module", "core"},    {"environment", env}};
            if (!via.logs.empty())
                form["logs"] = via.logs;
            if (isAccount(via.bot.account))
                form["dice"] = {{"id", via.bot.account}, {"platform", via.bot.platform}};
            if (panel) {
                for (const char* field : {"category", "module", "contact", "attachments"})
                    if (options.contains(field))
                        form[field] = options[field];
                if (!options.value("environment", true)) {
                    form.erase("environment");
                    form.erase("logs");
                } else if (auto app = str(options, "app"); !app.empty())
                    form["environment"]["app"] = preview(app, 64);
                if (!str(options, "source").empty())
                    d["source"] = options["source"];
            }
            d["category"] = form["category"];
            d["module"] = form["module"];
            d["bot"] = via.bot.id;
            d["token"] = randomHex(32);
            d["endpoint"] = endpoint();
            d["pending"] = form;
            d["sync"] = "queued";
        }
        save(d, dev ? now() : 0);
        return d;
    }

    J update(J& doc, const S& action, const S& text, bool master) {
        const bool dev = str(doc, "id")[0] == 'D';
        if (dev && !enabled)
            return error("disabled");
        // 首次提交被拒时，先把原因告诉使用者，而不是「等待上一条消息同步」。
        if (dev && doc.contains("pending") && str(doc, "sync") == "rejected" && doc["pending"].contains("id"))
            return error(str(doc, "retryError"));
        if (dev && doc.contains("pending"))
            return error("pending");
        const auto state = str(doc, "status");
        if (state == "closed" || state == "ignored")
            return error("closed");
        if (action == "reply") {
            if (!validText(text))
                return error("invalid");
            auto& messages = doc["messages"];
            if (messages.size() >= 100)
                return error("limit");
            const auto role = master ? "master" : "user";
            if (str(messages.back(), "role") == role && str(messages.back(), "text") == text)
                return error("duplicate");
            int count = 0;
            for (auto& m : messages)
                if (m.value("time", Epoch{}) > now() - 60 && str(m, "role") == role)
                    ++count;
            if (count >= 5)
                return error("rate");
            if (!dev) {
                messages.push_back(message(role, text));
                if (master)
                    doc["status"] = "processing";
            }
        } else if (action != "close")
            return error("invalid");
        if (dev) {
            doc["pending"] = {{"action", action}, {"text", text}, {"nonce", randomHex(12)}};
            doc["sync"] = "queued";
            doc.erase("retryError");
        } else {
            if (action == "close")
                doc["status"] = "closed";
            doc["unread"] = !master;
        }
        doc["updated"] = now();
        save(doc, dev ? now() : 0);
        return view(doc, true);
    }

    void deliver(const J& doc, bool master) {
        if (notify)
            try {
                notify(doc, master);
            } catch (...) { /* The inbox remains authoritative. */
            }
    }
};

Center::Center() : impl_(std::make_unique<Impl>()) {}
Center::~Center() {
    stop();
}
void Center::open(const S& path, Notify notify, Transport transport) {
    auto& p = *impl_;
    if (p.db)
        throw std::runtime_error("already open");
    sqlite3* db = nullptr;
    if (sqlite3_open_v2(path.c_str(), &db, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE | SQLITE_OPEN_FULLMUTEX,
                        nullptr) != SQLITE_OK ||
#ifndef _WIN32
        // Restrict the file before writing messages or developer ticket credentials.
        (path != ":memory:" && chmod(path.c_str(), S_IRUSR | S_IWUSR) != 0) ||
#endif
        sqlite3_exec(db,
                     "PRAGMA busy_timeout=3000;PRAGMA secure_delete=ON;"
                     "CREATE TABLE IF NOT EXISTS feedback(id TEXT PRIMARY KEY,owner TEXT,updated INTEGER,due "
                     "INTEGER,doc TEXT);"
                     "CREATE INDEX IF NOT EXISTS feedback_owner ON feedback(owner,updated);"
                     "CREATE INDEX IF NOT EXISTS feedback_due ON feedback(due);"
                     "CREATE TABLE IF NOT EXISTS feedback_settings(enabled INTEGER);"
                     "INSERT INTO feedback_settings SELECT 1 WHERE NOT EXISTS(SELECT * FROM feedback_settings);",
                     nullptr, nullptr, nullptr) != SQLITE_OK) {
        if (db)
            sqlite3_close(db);
        throw std::runtime_error("feedback database unavailable");
    }
    p.db = db;
    Statement setting(db, "SELECT enabled FROM feedback_settings");
    p.enabled = setting.row() && sqlite3_column_int(setting.stmt, 0);
    p.notify = std::move(notify);
    p.transport = transport ? std::move(transport) : request;
}
void Center::connect(Host host) {
    impl_->host = std::move(host);
}

J Center::command(const Sender& s, const S& args) try {
    auto& p = *impl_;
    auto body = trim(args), tail = body;
    const auto op = take(tail), owner = keyOf(s);
    Impl::Report via;
    if (op == "CONFIRM")
        via = p.report(s.adapter, true);
    std::unique_lock lock(p.mutex);
    if (!p.db || s.uid.empty() || s.adapter.empty())
        return error("unavailable");
    if (op.empty() || op == "HELP")
        return {{"help", true}};
    if (op == "LIST") {
        if (!s.privateChat)
            return error("private");
        return p.list(owner);
    }
    if (op == "DEV" || op == "CONFIRM") {
        if (!p.enabled)
            return error("disabled");
        std::erase_if(p.drafts, [](const auto& d) { return d.second.expires <= now(); });
        if (op == "DEV") {
            if (!validText(tail))
                return error("invalid");
            if (p.drafts.size() >= 500)
                return error("rate");
            auto& draft = p.drafts[owner];
            draft = {randomHex(3), tail, now() + 300};
            return {{"confirm", draft.code}};
        }
        auto it = p.drafts.find(owner);
        if (it == p.drafts.end() || upper(tail) != it->second.code)
            return error("expired");
        auto d = p.create(s, true, it->second.body, J::object(), via);
        if (d.contains("error"))
            return d;
        p.drafts.erase(it);
        return view(d);
    }
    const bool mutate = op == "REPLY" || op == "CLOSE";
    if (mutate || isTicket(op) || op.starts_with("#")) {
        S id = mutate ? take(tail) : op;
        if (id.starts_with("#"))
            id.erase(0, 1);
        if (!isTicket(id))
            return error("invalid");
        if (!s.privateChat && !mutate)
            return error("private");
        auto d = p.get(id);
        if (d.is_null())
            return error("missing");
        const bool master = s.master && id[0] == 'M' && d["adapter"] == s.adapter && d["platform"] == s.platform &&
                            d["self"] == s.self && d["owner"] != owner;
        if (!master && d["owner"] != owner)
            return error("missing");
        if (master && !s.privateChat)
            return error("private");
        if (!mutate) {
            if (master) {
                d["unread"] = false;
                p.save(d);
            }
            return view(d, true);
        }
        auto out = p.update(d, op == "REPLY" ? "reply" : "close", tail, master);
        if (out.contains("error"))
            return out;
        lock.unlock();
        if (id[0] == 'M')
            p.deliver(d, !master);
        return view(d);
    }
    auto doc = p.create(s, false, body);
    if (doc.contains("error"))
        return doc;
    lock.unlock();
    p.deliver(doc, true);
    return view(doc);
} catch (...) {
    return error("unavailable");
}

J Center::panel(const J& input) try {
    auto& p = *impl_;
    if (!input.is_object())
        return error("unavailable");
    auto action = str(input, "action"), id = upper(str(input, "id"));
    S text = trim(str(input, "text"));
    if (action == "list") {
        J bots = J::array();
        for (auto& b : p.bots())
            bots.push_back({{"id", b.id}, {"account", b.account}, {"platform", b.platform}, {"trusted", !b.key.empty()}});
        std::unique_lock lock(p.mutex);
        if (!p.db)
            return error("unavailable");
        auto out = p.list("panel", std::clamp(input.value("page", 0), 0, 1000000));
        out["bots"] = bots;
        return out;
    }
    if (action == "preview") {
        // Exactly what a report through this bot would carry besides the text.
        const auto via = p.report(str(input, "bot"), true);
        auto env = environment({});
        env.update(via.environment);
        return {{"environment", env}, {"logs", via.logs}};
    }
    Impl::Report via;
    if (action == "submit" || action == "forward") {
        auto chosen = str(input, "bot");
        if (chosen.empty() && action == "forward") {
            // The bot that received the message.
            std::lock_guard guard(p.mutex);
            if (p.db)
                chosen = str(p.get(id), "adapter");
        }
        // Clients that ask for diagnostics have shown the preview; others attach versions only.
        via = p.report(chosen, input.value("environment", true) && input.value("diagnostics", false));
    }
    std::unique_lock lock(p.mutex);
    if (!p.db)
        return error("unavailable");
    if (action == "settings" && input.contains("enabled") && input["enabled"].is_boolean()) {
        bool enabled = input["enabled"].get<bool>();
        Statement change(p.db, "UPDATE feedback_settings SET enabled=?");
        sqlite3_bind_int(change.stmt, 1, enabled);
        change.row();
        p.enabled = enabled;
        if (!enabled)
            p.drafts.clear();
        return {{"enabled", enabled}};
    }
    if (action == "submit") {
        auto options = input;
        options.erase("source");
        auto d = p.create({}, true, text, options, via);
        return d.contains("error") ? d : view(d, true);
    }
    auto d = p.get(id);
    if (d.is_null() || (id[0] == 'D' && d["owner"] != "panel"))
        return error("missing");
    const bool local = id[0] == 'M';
    if (action == "detail") {
        if (d["unread"] == true) {
            d["unread"] = false;
            Statement q(p.db, "UPDATE feedback SET doc=? WHERE id=?");
            q.bind(1, d.dump());
            q.bind(2, id);
            q.row();
        }
        return view(d, true);
    }
    if (action == "delete") {
        if (!local && d.contains("source")) {
            auto original = p.get(str(d, "source"));
            if (original.is_object() && original["linked"] == id) {
                original.erase("linked");
                p.save(original);
            }
        }
        Statement q(p.db, "DELETE FROM feedback WHERE id=?");
        q.bind(1, id);
        q.row();
        return {{"deleted", true}};
    }
    if (action == "retry" && !local) {
        if (!p.enabled)
            return error("disabled");
        if (str(d, "endpoint") != endpoint())
            return error("endpoint");
        d["sync"] = "queued";
        d.erase("retryError");
        p.save(d, now());
        return view(d);
    }
    if (action == "forward" && local) {
        if (d.contains("linked"))
            return error("duplicate");
        auto options = input;
        options["source"] = id;
        // Both ends of the link must survive a restart together.
        Statement begin(p.db, "BEGIN IMMEDIATE");
        begin.row();
        try {
            auto official = p.create({}, true, text, options, via);
            if (official.contains("error")) {
                Statement rollback(p.db, "ROLLBACK");
                rollback.row();
                return official;
            }
            d["linked"] = official["id"];
            d["status"] = "processing";
            d["updated"] = now();
            p.save(d);
            Statement commit(p.db, "COMMIT");
            commit.row();
            return view(official, true);
        } catch (...) {
            sqlite3_exec(p.db, "ROLLBACK", nullptr, nullptr, nullptr);
            throw;
        }
    }
    if (action == "status" && local) {
        auto state = str(input, "status");
        if (state != "open" && state != "processing" && state != "closed" && state != "ignored")
            return error("invalid");
        d["status"] = state;
        d["updated"] = now();
        d["unread"] = false;
        p.save(d);
        return view(d, true);
    }
    auto out = p.update(d, action, text, local);
    lock.unlock();
    if (local && !out.contains("error"))
        p.deliver(d, false);
    return out;
} catch (...) {
    return error("invalid");
}

// Only one background worker owns HTTP. SQLite is never locked while awaiting a server.
bool Center::syncOne() {
    auto& p = *impl_;
    std::unique_lock lock(p.mutex);
    if (!p.db || !p.enabled)
        return false;
    J copy;
    {
        Statement q(p.db, "SELECT doc FROM feedback WHERE due>0 AND due<=? ORDER BY due,rowid LIMIT 1");
        sqlite3_bind_int64(q.stmt, 1, now());
        if (!q.row())
            return false;
        copy = q.read();
    }
    auto id = str(copy, "id");
    auto payload = copy.value("pending", J{{"action", "get"}});
    lock.unlock();
    J result;
    const bool submission = payload.contains("id");
    // The key is read when sending, never stored with the report.
    S key;
    if (submission)
        if (auto via = p.bot(str(copy, "bot")); via.id == str(copy, "bot"))
            key = via.key;
    if (str(copy, "endpoint") != endpoint())
        result = error("endpoint");
    else
        try {
            result = p.transport(submission ? "/v1/tickets" : "/v1/tickets/" + id, str(copy, "token"), key, payload);
        } catch (...) {
            result = error("unavailable");
        }
    lock.lock();
    auto d = p.get(id);
    if (d.is_null() || str(d, "token") != str(copy, "token") ||
        d.value("pending", J{}) != copy.value("pending", J{}))
        return true;
    // A remote close or duplicate while we were offline cannot be fixed by replay.
    // Fetch the authoritative thread once instead of retrying the mutation forever.
    const auto reason = str(result, "error");
    const bool mutation = payload.value("action", "") == "reply" || payload.value("action", "") == "close";
    if (mutation && (reason == "closed" || reason == "duplicate" || reason == "limit")) {
        d.erase("pending");
        d["sync"] = "queued";
        p.save(d, now());
        return true;
    }
    if (finalRejection(reason)) {
        // 被拒的回复或关闭不再保留，否则这张反馈会一直卡在「等待上一条消息同步」。
        // 首次提交保留原内容，手动重试时原样再送一次。
        if (mutation)
            d.erase("pending");
        d.erase("retries");
        d["sync"] = "rejected";
        d["retryError"] = reason;
        p.save(d, 0);
        return true;
    }
    if (str(result, "id") != id || !result.contains("messages") || !result["messages"].is_array() ||
        result["messages"].empty() || !result.contains("status")) {
        auto retries = std::min(d.value("retries", 0) + 1, 7);
        d["retries"] = retries;
        d["sync"] = "failed";
        d["retryError"] = str(result, "error");
        p.save(d, now() + std::min(3600, 30 * (1 << std::min(retries, 6))));
        return true;
    }
    const auto previous = d["messages"].size();
    const auto& remoteMessages = result["messages"];
    bool reply = remoteMessages.size() > previous && str(remoteMessages.back(), "role") == "team";
    for (auto k : {"messages", "status", "version", "issue", "updated"})
        if (result.contains(k))
            d[k] = result[k];
    d.erase("pending");
    d.erase("retries");
    d.erase("retryError");
    d["sync"] = "sent";
    if (reply)
        d["unread"] = true;
    // 未结的每 15 分钟查一次（按编号错开），已关闭的每天查一次，关闭 30 天后不再查。
    const bool finished = d["status"] == "closed" || d["status"] == "ignored";
    Epoch due = now() + (finished ? 86400 : 900 + static_cast<Epoch>(std::hash<S>{}(id) % 120));
    if (str(d["messages"].back(), "event") == "released" ||
        (finished && d.value("updated", now()) < now() - 30 * 86400))
        due = 0;
    p.save(d, due);
    J linked;
    if (reply && d.contains("source") && str(d["messages"].back(), "event") == "released") {
        linked = p.get(str(d, "source"));
        if (!linked.is_null() && linked["linked"] == id && linked["status"] != "ignored" &&
            linked["status"] != "closed") {
            linked["messages"].push_back(d["messages"].back());
            linked["version"] = d.value("version", "");
            linked["status"] = "closed";
            linked["updated"] = now();
            linked["unread"] = true;
            p.save(linked);
        } else
            linked = nullptr;
    }
    lock.unlock();
    if (reply && d["owner"] != "panel")
        p.deliver(d, false);
    if (!linked.is_null())
        p.deliver(linked, false);
    return true;
}
void Center::start() {
    if (worker_.joinable())
        return;
    stopping_ = false;
    worker_ = std::thread([this] {
        while (!stopping_) {
            try {
                if (syncOne())
                    continue;
            } catch (...) {
            }
            for (int n = 0; n < 10 && !stopping_; ++n)
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
    });
}
void Center::stop() {
    if (worker_.joinable()) {
        stopping_ = true;
        worker_.join();
    }
}
} // namespace dice::feedback
