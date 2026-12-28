#pragma once
// 规则包的导入、更新、导出：校验压缩包与规则文件，不涉及 HTTP。
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>
#include <drogon/utils/Utilities.h>
#include <nlohmann/json.hpp>

#include "../common/libcurl_http.h"
#include "../core/command_router.h"
#include "backup_archive.h"

namespace dice::rulepack_library {

using json = nlohmann::json;
namespace fs = std::filesystem;

inline fs::path path(const std::string& text) { return fs::path(std::u8string(text.begin(), text.end())); }
inline std::string readFile(const fs::path& file) {
    std::ifstream in(file, std::ios::binary);
    std::string body((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (body.rfind("\xEF\xBB\xBF", 0) == 0) body.erase(0, 3);
    return body;
}
inline void writeFile(const fs::path& file, const std::string& body) {
    fs::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(body.data(), static_cast<std::streamsize>(body.size()));
    if (!out) throw std::runtime_error("无法写入文件 " + u8str(file.filename()));
}
/// 去掉 data:…;base64, 前缀后解码。
inline std::string decodeUpload(std::string content) {
    if (const auto mark = content.find(","); mark != std::string::npos && content.rfind("data:", 0) == 0) content.erase(0, mark + 1);
    return drogon::utils::base64Decode(content);
}
inline bool endsWith(const std::string& text, const std::string& suffix) {
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}
inline std::string nextTag() {
    static std::atomic<unsigned long long> sequence{0};
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count())
        + "_" + std::to_string(sequence.fetch_add(1));
}
inline bool safeFolder(const std::string& value) {
    if (value.empty() || value.size() > 128 || value == "." || value == ".." || value.back() == '.' || value.back() == ' ' || value.front() == '_') return false;
    for (const unsigned char c : value) if (c < 0x20 || c == 0x7f || std::string_view("<>:\"/\\|?*").find(static_cast<char>(c)) != std::string_view::npos) return false;
    std::string upper = value.substr(0, value.find('.'));
    std::transform(upper.begin(), upper.end(), upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    static const std::regex reserved("^(CON|PRN|AUX|NUL|COM[1-9]|LPT[1-9])$");
    return !std::regex_match(upper, reserved);
}
/// 由规则名得到文件名，去掉不能用于文件名的字符。
inline std::string fileNameFor(const std::string& name) {
    std::string out;
    for (const unsigned char c : name) out += c < 0x20 || std::string_view("<>:\"/\\|?*").find(static_cast<char>(c)) != std::string_view::npos ? '_' : static_cast<char>(c);
    while (!out.empty() && (out.back() == '.' || out.back() == ' ')) out.pop_back();
    if (out.size() > 100) { out.resize(100); while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) out.pop_back(); if (!out.empty()) out.pop_back(); }
    return safeFolder(out) ? out : "rule-" + nextTag();
}
inline bool safeArchiveEntry(std::string entry) {
    if (!entry.empty() && entry.back() == '/') entry.pop_back();
    if (entry.empty() || entry.front() == '/' || entry.find('\\') != std::string::npos || entry.find(':') != std::string::npos || entry.find('\0') != std::string::npos) return false;
    std::istringstream parts(entry);
    for (std::string part; std::getline(parts, part, '/');) if (part.empty() || part == "." || part == "..") return false;
    return true;
}
/// 读取 ZIP central directory，在解压前限制总展开大小，并校验 central/local 文件名一致。
inline void validateZip(const std::string& bytes) {
    const auto u16 = [&](size_t p) -> uint16_t { return static_cast<uint16_t>(static_cast<unsigned char>(bytes[p]) | (static_cast<unsigned char>(bytes[p + 1]) << 8)); };
    const auto u32 = [&](size_t p) -> uint32_t { return static_cast<uint32_t>(u16(p)) | (static_cast<uint32_t>(u16(p + 2)) << 16); };
    const auto sig = [&](size_t p, uint32_t value) { return p + 4 <= bytes.size() && u32(p) == value; };
    const auto reject = [](const char* message) { throw std::runtime_error(message); };
    if (bytes.size() > 32u * 1024u * 1024u) reject("规则包压缩文件不能超过 32 MiB");
    if (bytes.size() < 22) reject("不是有效的 ZIP 文件");
    const size_t minimum = bytes.size() > 65557 ? bytes.size() - 65557 : 0;
    size_t end = bytes.size() - 22;
    while (!sig(end, 0x06054b50u)) { if (end == minimum) reject("ZIP 目录损坏"); --end; }
    if (end + 22u + u16(end + 20) > bytes.size()) reject("ZIP 目录损坏");
    const uint16_t count = u16(end + 10);
    const uint32_t size = u32(end + 12), offset = u32(end + 16);
    if (u16(end + 4) != 0 || u16(end + 6) != 0 || u16(end + 8) != count || count == 0 || count == 0xffffu || size == 0xffffffffu || offset == 0xffffffffu)
        reject("不支持分卷、空包或 ZIP64 规则包");
    if (count > 2048 || static_cast<uint64_t>(offset) + size > bytes.size()) reject("ZIP 文件数量或目录范围异常");
    size_t pos = offset;
    uint64_t total = 0;
    std::unordered_set<std::string> names;
    for (uint16_t i = 0; i < count; ++i) {
        if (!sig(pos, 0x02014b50u) || pos + 46 > bytes.size()) reject("ZIP central directory 损坏");
        const uint16_t flags = u16(pos + 8), method = u16(pos + 10), nameLength = u16(pos + 28);
        const uint32_t local = u32(pos + 42);
        const size_t next = pos + 46u + nameLength + u16(pos + 30) + u16(pos + 32);
        if (nameLength == 0 || next > bytes.size() || next > static_cast<uint64_t>(offset) + size) reject("ZIP 文件名或目录项损坏");
        const std::string name = bytes.substr(pos + 46, nameLength);
        if (!safeArchiveEntry(name)) reject("压缩包包含不安全的文件路径");
        if (!names.insert(utils::toLower(name)).second) reject("压缩包包含重复或大小写冲突的文件路径");
        if ((flags & 1u) != 0 || (method != 0 && method != 8)) reject("规则包不支持加密或特殊压缩算法");
        if (((u32(pos + 38) >> 16) & 0170000u) == 0120000u) reject("规则包不允许包含符号链接");
        if ((total += u32(pos + 24)) > 128u * 1024u * 1024u) reject("规则包解压后不能超过 128 MiB");
        if (!sig(local, 0x04034b50u) || static_cast<uint64_t>(local) + 30 > bytes.size()) reject("ZIP local header 损坏");
        const uint16_t localLength = u16(local + 26);
        if (static_cast<uint64_t>(local) + 30u + localLength + u16(local + 28) > bytes.size() || bytes.compare(local + 30, localLength, name) != 0) reject("ZIP 文件名索引不一致");
        pos = next;
    }
}

// ─── 规则内容 ────────────────────────────────────────────────

/// 预览用的概况。
inline json summary(const json& pack) {
    std::shared_lock<std::shared_mutex> lock(rulesLock());
    const auto rule = CommandRouter::parseRule(CommandRouter::resolveRuleUnlocked(pack));
    lock.unlock();
    json attributes = json::array(), commands = json::array(), create = json::array(), decks = json::array(), levels = json::array();
    for (const auto& item : rule.attributes) attributes.push_back(item.name);
    for (const auto& [name, unused] : rule.commands) commands.push_back(name);
    for (const auto& [name, unused] : rule.create) create.push_back(name);
    for (const auto& [name, unused] : rule.decks) decks.push_back(name);
    for (const auto& level : rule.check.levels) levels.push_back(level.name);
    return {{"name", rule.name}, {"fullName", rule.fullName}, {"version", rule.version}, {"author", rule.author}, {"description", rule.description},
        {"keys", rule.keys}, {"diceSides", rule.diceSides}, {"check", rule.check.custom() ? json(rule.check.dice) : json("")}, {"levels", levels},
        {"attributes", attributes}, {"commands", commands}, {"create", create}, {"decks", decks},
        {"entries", rule.entries.size()}, {"help", rule.help.size()}, {"texts", rule.texts.size()}, {"disabled", rule.disabled}, {"basedOnCoc", rule.coc}};
}
inline json problems(const json& pack) {
    json out = json::array();
    for (const auto& problem : rule_pack::validate(pack)) out.push_back({{"code", problem.code}, {"where", problem.where}});
    return out;
}
struct RuleText { json pack; bool converted = false; };
/// JSON、分享码、海豹规则模板（JSON / YAML）。认不出时返回空。
inline std::optional<RuleText> readRule(const std::string& text) {
    if (auto shared = rule_pack::decodeShare(text)) return RuleText{std::move(*shared)};
    auto pack = json::parse(text, nullptr, false, true);
    const bool seal = pack.is_object() && (pack.contains("templateVer") || pack.contains("setConfig") || pack.contains("defaultsComputed") || pack.contains("nameTemplate")
        || (pack.contains("commands") && pack["commands"].is_object() && pack["commands"].contains("set")));
    if (pack.is_object() && !seal) return rule_pack::looksLikePack(pack) ? std::optional<RuleText>(RuleText{std::move(pack)}) : std::nullopt;
    if (auto converted = seal_rule::convert(text); converted && rule_pack::looksLikePack(*converted) && converted->contains("name")) return RuleText{std::move(*converted), true};
    return std::nullopt;
}
/// 已安装的同名规则文件（data/rules）；没有时返回新文件名。
struct RuleTarget { std::string file, version; bool exists = false; };
inline RuleTarget ruleTarget(const std::string& name) {
    std::shared_lock<std::shared_mutex> lock(rulesLock());
    for (const auto& pack : CommandRouter::rulePacks())
        if (pack.ownerBundle.empty() && utils::toLower(pack.name) == utils::toLower(name)) return {CommandRouter::ruleBaseFile(pack.file), pack.version, true};
    return {fileNameFor(name) + ".json", {}, false};
}
/// 已被其他规则使用的切换关键字。
inline json keyOwners(const std::vector<std::string>& keys, const std::string& ownName, const std::string& ownFolder = {}) {
    json out = json::array();
    std::shared_lock<std::shared_mutex> lock(rulesLock());
    for (const auto& key : keys) if (const auto* entry = CommandRouter::findRuleUnlocked(key)) {
        const bool own = ownFolder.empty() ? entry->bundle.empty() && utils::toLower(entry->rule->name) == utils::toLower(ownName)
                                           : CommandRouter::ruleBaseFile(entry->bundle) == ownFolder;
        const bool listed = std::any_of(entry->rule->keys.begin(), entry->rule->keys.end(), [&](const std::string& each) { return utils::toLower(each) == utils::toLower(key); });
        if (!own && listed) out.push_back({{"key", key}, {"owner", entry->rule->fullName}});
    }
    return out;
}

// ─── 压缩包 ──────────────────────────────────────────────────

/// 解压到 data/rulepacks/_imp_* 并检查过的规则包；析构时删除临时目录。
struct Staged {
    fs::path root, source;
    std::string folder, name, version, author, description;
    std::vector<std::string> keys, js, lua, decks, cards, help;
    json rules = json::array();
    bool converted = false;

    Staged() = default;
    Staged(const Staged&) = delete;
    Staged& operator=(const Staged&) = delete;
    ~Staged() { std::error_code ec; if (!root.empty()) fs::remove_all(root, ec); }
};
/// 海豹扩展包（.sealpack）改写成规则包的目录结构。
inline void convertSealPackage(const fs::path& dir) {
    json manifest = json::object();
    std::istringstream lines(readFile(dir / "info.toml"));
    static const std::regex pair("^\\s*(id|name|version|description|authors)\\s*=\\s*(.+?)\\s*$");
    std::string section;
    for (std::string line; std::getline(lines, line);) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.rfind("[", 0) == 0) { section = line; continue; }
        if (std::smatch match; section == "[package]" && std::regex_match(line, match, pair)) {
            const auto value = json::parse(match[2].str(), nullptr, false);
            if (value.is_string()) manifest[match[1].str()] = value;
            else if (value.is_array()) { std::string names; for (const auto& each : value) if (each.is_string()) names += (names.empty() ? "" : "、") + each.get<std::string>(); manifest["author"] = names; }
        }
    }
    if (manifest.contains("id")) { auto id = manifest["id"].get<std::string>(); std::replace(id.begin(), id.end(), '/', '-'); manifest["id"] = id; }
    std::error_code ec;
    if (fs::is_directory(dir / "templates", ec)) for (const auto& entry : fs::recursive_directory_iterator(dir / "templates"))
        if (entry.is_regular_file()) if (const auto pack = seal_rule::convert(readFile(entry.path())))
            writeFile(dir / "rules" / path(u8str(entry.path().stem()) + ".json"), pack->dump(2));
    if (fs::is_directory(dir / "scripts", ec)) fs::rename(dir / "scripts", dir / "js", ec);
    writeFile(dir / "pack.json", manifest.dump(2));
}
inline std::unique_ptr<Staged> stage(const std::string& bytes, const std::string& filename) {
    validateZip(bytes);
    auto out = std::make_unique<Staged>();
    out->root = path("data/rulepacks/_imp_" + nextTag());
    fs::create_directories(out->root);
    const auto archive = out->root / "upload.zip";
    writeFile(archive, bytes);
    const auto work = out->root / "files";
    fs::create_directories(work);
    if (backup::zipExtract(archive, work).exitCode != 0) throw std::runtime_error("规则包解压失败");
    size_t files = 0;
    uintmax_t total = 0;
    for (const auto& entry : fs::recursive_directory_iterator(work)) {
        const auto status = entry.symlink_status();
        if (fs::is_symlink(status)) throw std::runtime_error("规则包不允许包含符号链接");
        if (!fs::is_regular_file(status)) continue;
        if (++files > 2048 || (total += entry.file_size()) > 128u * 1024u * 1024u) throw std::runtime_error("规则包文件过多或过大");
    }
    std::error_code ec;
    const auto manifestIn = [&](const fs::path& dir) { return fs::is_regular_file(dir / "pack.json", ec) || fs::is_regular_file(dir / "info.toml", ec); };
    out->source = work;
    if (!manifestIn(work)) {
        std::vector<fs::path> dirs;
        for (const auto& entry : fs::directory_iterator(work)) if (entry.is_directory() && u8str(entry.path().filename()) != "__MACOSX") dirs.push_back(entry.path());
        if (dirs.size() != 1 || !manifestIn(dirs.front())) throw std::runtime_error("规则包必须在根目录或唯一子目录中包含 pack.json");
        out->source = dirs.front();
    }
    const auto& source = out->source;
    if (!fs::is_regular_file(source / "pack.json", ec)) { convertSealPackage(source); out->converted = true; }

    const auto manifest = json::parse(readFile(source / "pack.json"), nullptr, false, true);
    if (!manifest.is_object()) throw std::runtime_error("pack.json 不是有效的 JSON 对象");
    const auto field = [&](const char* key) { const auto it = manifest.find(key); return it != manifest.end() && it->is_string() ? it->get<std::string>() : std::string(); };
    out->name = field("name");
    if (out->name.empty() || out->name.size() > 128) throw std::runtime_error("pack.json 的 name 必须为 1-128 字节");
    out->version = field("version");
    out->author = field("author");
    out->description = field("description");
    const auto addKeys = [&](const json& values, const std::string& where) {
        if (!values.is_array()) throw std::runtime_error(where + " 必须是字符串数组");
        for (const auto& value : values) {
            if (!value.is_string() || value.get_ref<const std::string&>().empty()) throw std::runtime_error(where + " 包含空值或非字符串");
            const auto key = value.get<std::string>();
            if (key.size() > 64 || key.find_first_of(" \t\r\n") != std::string::npos) throw std::runtime_error(where + " 的激活键不能超过 64 字节或包含空白");
            if (std::none_of(out->keys.begin(), out->keys.end(), [&](const std::string& old) { return utils::toLower(old) == utils::toLower(key); })) out->keys.push_back(key);
        }
    };
    if (manifest.contains("setKeys")) addKeys(manifest["setKeys"], "pack.json.setKeys");
    if (fs::is_directory(source / "rules", ec)) for (const auto& entry : fs::directory_iterator(source / "rules")) {
        const auto file = u8str(entry.path().filename());
        if (!entry.is_regular_file() || (!endsWith(file, ".json") && !endsWith(file, ".json.disabled"))) continue;
        auto rule = json::parse(readFile(entry.path()), nullptr, false);
        if (!rule.is_object()) throw std::runtime_error("规则文件 " + file + " 不是有效的 JSON 对象");
        if (rule.contains("set") && rule["set"].is_object() && rule["set"].contains("keys")) addKeys(rule["set"]["keys"], file + ".set.keys");
        auto item = summary(rule);
        item["file"] = file;
        item["problems"] = problems(rule);
        out->rules.push_back(std::move(item));
    }
    if (fs::is_directory(source / "helpdoc", ec)) for (const auto& entry : fs::recursive_directory_iterator(source / "helpdoc")) {
        if (!entry.is_regular_file() || entry.path().extension() != ".json") continue;
        const auto file = u8str(entry.path().filename());
        const auto doc = json::parse(readFile(entry.path()), nullptr, false, true);
        if (!doc.is_object() || !doc.contains("helpdoc") || !doc["helpdoc"].is_object()) throw std::runtime_error("帮助文件 " + file + " 缺少 helpdoc 对象");
        out->help.push_back(file);
    }
    for (const auto& [sub, names] : {std::pair<const char*, std::vector<std::string>*>{"decks", &out->decks}, {"card-templates", &out->cards}})
        if (fs::is_directory(source / sub, ec)) for (const auto& entry : fs::directory_iterator(source / sub))
            if (entry.is_regular_file()) names->push_back(u8str(entry.path().filename()));
    if (fs::is_directory(source / "js", ec)) for (const auto& entry : fs::directory_iterator(source / "js"))
        if (entry.is_regular_file() && entry.path().extension() == ".js") out->js.push_back(u8str(entry.path().filename()));
    if (fs::is_directory(source / "lua", ec)) for (const auto& entry : fs::directory_iterator(source / "lua")) {
        if (entry.is_directory()) out->lua.push_back(u8str(entry.path().filename()));
        else if (entry.path().extension() == ".lua") out->lua.push_back(u8str(entry.path().stem()));
    }
    if (out->rules.empty() && out->help.empty() && out->js.empty() && out->lua.empty() && out->decks.empty() && out->cards.empty())
        throw std::runtime_error("规则包没有可加载的 rules、helpdoc、decks、card-templates、lua 或 js 内容");
    if (out->keys.empty()) throw std::runtime_error("规则包必须通过 pack.json.setKeys 或 rules/*.json 的 set.keys 声明至少一个激活键");
    out->folder = field("id");
    if (out->folder.empty()) out->folder = source == work ? u8str(path(filename).stem()) : u8str(source.filename());
    if (!safeFolder(out->folder) || endsWith(out->folder, ".disabled")) throw std::runtime_error("规则包目录标识无效；可在 pack.json 中设置安全的 id");
    return out;
}
/// 已安装的同标识规则包。
inline std::optional<CommandRouter::RulePackBundle> installed(const std::string& folder) {
    std::shared_lock<std::shared_mutex> lock(rulesLock());
    for (const auto& bundle : CommandRouter::rulePackBundles()) if (CommandRouter::ruleBaseFile(bundle.folder) == CommandRouter::ruleBaseFile(folder)) return bundle;
    return std::nullopt;
}
/// 把规则包目录打包成 ZIP。
inline std::string exportBundle(const fs::path& dir) {
    std::vector<fs::path> members;
    for (const auto& entry : fs::directory_iterator(dir)) members.push_back(entry.path().filename());
    const auto archive = path("data/rulepacks/_imp_" + nextTag() + ".zip");
    const auto result = backup::zipCreate(dir, archive, members);
    std::ifstream in(archive, std::ios::binary);
    std::string bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::error_code ec;
    fs::remove(archive, ec);
    if (result.exitCode != 0 || bytes.empty()) throw std::runtime_error("规则包打包失败");
    return bytes;
}
/// 从链接下载；GitHub 的文件页面改为原始文件地址。
inline std::string download(std::string url) {
    static const std::regex blob("^https://github\\.com/([^/]+/[^/]+)/blob/(.+)$");
    url = std::regex_replace(url, blob, "https://raw.githubusercontent.com/$1/$2");
    if (url.rfind("https://", 0) != 0) throw std::runtime_error("只支持 https 链接");
    http::Fetch request;
    request.url = url;
    request.maxBytes = 32u * 1024u * 1024u;
    request.timeoutSec = 60;
    const auto response = http::fetch(request);
    if (!response.transportOk()) throw std::runtime_error(response.error.empty() ? "下载失败" : "下载失败：" + response.error);
    if (!response.ok()) throw std::runtime_error("下载失败：HTTP " + std::to_string(response.http));
    return response.body;
}

/// 导入前的检查。@p bytes 是文件内容或粘贴的文字。
inline json inspect(std::string bytes, std::string filename) {
    json out;
    const auto trimmed = [](const std::string& text) {
        const auto first = text.find_first_not_of(" \t\r\n");
        return first == std::string::npos ? std::string() : text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
    };
    if (const auto link = trimmed(bytes); link.size() < 2048 && link.rfind("https://", 0) == 0 && link.find_first_of(" \r\n") == std::string::npos) {
        bytes = download(link);
        filename = link.substr(link.find_last_of('/') + 1);
        filename = filename.substr(0, filename.find_first_of("?#"));
        out["downloaded"] = true;
    }
    if (bytes.rfind("PK", 0) == 0) {
        const auto pack = stage(bytes, filename.empty() ? "pack.zip" : filename);
        const auto old = installed(pack->folder);
        out["kind"] = "bundle";
        out["folder"] = pack->folder;
        out["filename"] = filename;
        out["exists"] = old.has_value();
        out["currentVersion"] = old ? old->version : std::string();
        out["converted"] = pack->converted;
        out["keyOwners"] = keyOwners(pack->keys, {}, pack->folder);
        out["bundle"] = {{"name", pack->name}, {"version", pack->version}, {"author", pack->author}, {"description", pack->description}, {"keys", pack->keys},
            {"rules", pack->rules}, {"js", pack->js}, {"lua", pack->lua}, {"decks", pack->decks}, {"cards", pack->cards}, {"help", pack->help}};
        if (out.contains("downloaded")) out["data"] = drogon::utils::base64Encode(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size());
        return out;
    }
    const auto rule = readRule(bytes);
    if (!rule) throw std::runtime_error("没有找到规则内容。支持规则 JSON、分享码、规则包 ZIP 与海豹规则模板。");
    auto pack = rule->pack;
    if (pack.value("name", std::string()).empty()) pack["name"] = u8str(path(filename).stem()).empty() ? "rule" : u8str(path(filename).stem());
    const auto name = pack["name"].get<std::string>();
    const auto target = ruleTarget(name);
    out["kind"] = "rule";
    out["content"] = pack.dump(2);
    out["file"] = target.file;
    out["exists"] = target.exists;
    out["builtin"] = CommandRouter::isBuiltinRulePack(target.file);
    out["currentVersion"] = target.version;
    out["converted"] = rule->converted;
    out["rule"] = summary(pack);
    out["problems"] = problems(pack);
    out["keyOwners"] = keyOwners(out["rule"]["keys"].get<std::vector<std::string>>(), name);
    return out;
}

}  // namespace dice::rulepack_library
