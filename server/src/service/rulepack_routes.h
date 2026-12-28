#pragma once
// 规则与规则包的管理接口：列表、预览导入、分享、编辑、试运行。
#include <mutex>
#include <drogon/drogon.h>

#include "../config/config_manager.h"
#include "../core/deck/card_deck.h"
#include "../core/mod/js_plugin_manager.h"
#include "../core/mod/lua_plugin_manager.h"
#include "../i18n/i18n.h"
#include "rulepack_library.h"

namespace dice {

inline void registerRulepackRoutes(drogon::HttpAppFramework& app, CommandRouter& router, JsPluginManager& jsMod, LuaPluginManager& luaMod,
                                   CardDeck& cardDeck, ConfigManager& cfg, const I18n& i18n) {
    using json = nlohmann::json;
    using Request = drogon::HttpRequestPtr;
    using Callback = std::function<void(const drogon::HttpResponsePtr&)>;
    namespace fs = std::filesystem;
    namespace library = rulepack_library;
    static std::mutex transactions;
    static const std::string kDisabled = ".disabled";

    // 处理函数返回 data；抛出异常时把信息交给界面。
    const auto handle = [](std::function<json(const Request&)> handler) {
        return [handler = std::move(handler)](const Request& request, Callback&& callback) {
            json out;
            try { out = {{"code", 0}, {"message", "ok"}, {"data", handler(request)}}; }
            catch (const std::exception& e) { out = {{"code", 1}, {"message", e.what()}}; }
            auto response = drogon::HttpResponse::newHttpResponse();
            response->setContentTypeCode(drogon::CT_APPLICATION_JSON);
            response->setBody(out.dump(-1, ' ', false, json::error_handler_t::replace));
            callback(response);
        };
    };
    const auto body = [](const Request& request) {
        auto value = json::parse(request->body());
        if (!value.is_object()) throw std::runtime_error("请求内容应为 JSON 对象");
        return value;
    };
    const auto name = [](const json& value, const char* key) {   // 只取文件名部分
        auto text = value.value(key, std::string());
        if (const auto slash = text.find_last_of("/\\"); slash != std::string::npos) text.erase(0, slash + 1);
        if (text.empty() || !library::safeFolder(CommandRouter::ruleBaseFile(text))) throw std::runtime_error(std::string(key) + " 无效");
        return text;
    };
    const auto exists = [](const fs::path& path) { std::error_code ec; return fs::exists(path, ec); };
    const auto reloadRules = [] { return CommandRouter::reloadRulePacks({"rules", "data/rules"}); };
    // 规则包带有插件、牌堆与帮助文档，全部重新读取。返回错误文字，成功时为空。
    const auto reloadBundles = [&luaMod, &jsMod, &cardDeck, reloadRules]() -> std::string {
        try {
            reloadRules();
            CommandRouter::loadHelpDocs();
            std::vector<std::string> luaDirs, jsDirs;
            CommandRouter::packPluginDirs(luaDirs, jsDirs);
            luaMod.setExtraDirs(luaDirs);
            luaMod.reload();
            jsMod.setExtraDirs(jsDirs);
            jsMod.reload(jsMod.pluginDir().empty() ? "data/plugins/js" : jsMod.pluginDir());
            CommandRouter::reloadJsGameSystems(jsMod.gameSystemTemplates());
            cardDeck.reload(CommandRouter::deckDirectories());
            return {};
        } catch (const std::exception& e) {
            DICE_LOG_ERROR("规则包重新加载失败：{}", e.what());
            return e.what();
        } catch (...) { return "unknown reload error"; }
    };
    const auto bundleList = [] {
        json out = json::array();
        std::shared_lock<std::shared_mutex> lock(rulesLock());
        for (const auto& b : CommandRouter::rulePackBundles())
            out.push_back({{"name", b.name}, {"folder", b.folder}, {"version", b.version}, {"author", b.author}, {"description", b.description},
                {"enabled", b.enabled}, {"setKeys", b.setKeys}, {"ruleFiles", b.ruleFiles}, {"cmdCount", b.cmdCount}, {"helpdocEntries", b.helpdocEntries},
                {"luaMods", b.luaMods}, {"jsPlugins", b.jsPlugins}, {"ruleNames", b.ruleNames}, {"helpdocFiles", b.helpdocFiles}, {"luaNames", b.luaNames},
                {"jsNames", b.jsNames}, {"deckFiles", b.deckFiles}, {"cardFiles", b.cardFiles}});
        return json{{"bundles", out}};
    };
    /// 规则文件的位置：包内文件，或 data/rules、rules、随包目录。
    const auto locate = [exists, name](const json& value) -> fs::path {
        const auto file = name(value, "file");
        if (!value.value("folder", std::string()).empty()) {
            const auto path = library::path("data/rulepacks/" + name(value, "folder")) / "rules" / library::path(file);
            if (!exists(path)) throw std::runtime_error("未找到该规则文件");
            return path;
        }
        for (const char* dir : {"data/rules", "rules", "i18n/rules"}) if (const auto path = fs::path(dir) / library::path(file); exists(path)) return path;
        throw std::runtime_error("未找到该规则文件");
    };

    // ── 规则文件 ──
    app.registerHandler("/api/rules", handle([&cfg](const Request&) {
        json packs = json::array(), plugins = json::array(), choices = json::array();
        std::shared_lock<std::shared_mutex> lock(rulesLock());
        for (const auto& p : CommandRouter::rulePacks()) {
            json custom = json::array(), alias = json::array(), options = json::object();
            for (const auto& [command, unused] : p.customCmds) custom.push_back(command);
            for (const auto& [from, to] : p.cmdAlias) alias.push_back({{"from", from}, {"to", to}});
            if (const auto it = p.source->find("options"); it != p.source->end() && it->is_object()) options = *it;
            packs.push_back({{"name", p.name}, {"fullName", p.fullName}, {"version", p.version}, {"author", p.author}, {"description", p.description},
                {"file", p.file}, {"diceSides", p.diceSides}, {"setKeys", p.setKeys}, {"mechanics", p.mechanics}, {"options", options},
                {"aliasGroups", p.aliasGroups}, {"computedCount", p.computedCount}, {"manualCount", p.manualCount}, {"attributeCount", p.attributeCount},
                {"customCheck", p.customCheck}, {"enabled", p.enabled}, {"customCmds", custom}, {"cmdAlias", alias}, {"disableCmds", p.disableCmds},
                {"helpCount", p.helpEntries.size()}, {"ownerBundle", p.ownerBundle}, {"ownerBundleFolder", p.ownerBundleFolder},
                {"builtin", CommandRouter::isBuiltinRulePack(p.file)}});
        }
        for (const auto& entry : CommandRouter::ruleEntries()) {
            const auto& rule = *entry.rule;
            if (!entry.plugin.empty()) plugins.push_back({{"plugin", entry.plugin}, {"name", rule.name}, {"fullName", rule.fullName}, {"setKeys", rule.keys}});
            if (!rule.keys.empty()) choices.push_back({{"key", rule.keys.front()}, {"name", rule.fullName}});
        }
        return json{{"packs", packs}, {"plugins", plugins}, {"choices", choices}, {"default", cfg.get<std::string>("dice/default_rule", std::string())}};
    }), {drogon::Get});
    app.registerHandler("/api/rules/default", handle([&cfg, body](const Request& request) {
        const auto key = body(request).value("key", std::string());
        if (!key.empty() && !CommandRouter::findRule(key)) throw std::runtime_error("没有这个规则");
        cfg.set<std::string>("dice/default_rule", key);
        cfg.save();
        return json{{"default", key}};
    }), {drogon::Put});
    app.registerHandler("/api/rules/file", handle([locate](const Request& request) {
        const json where{{"file", request->getParameter("file")}, {"folder", request->getParameter("folder")}};
        return json{{"file", where["file"]}, {"content", library::readFile(locate(where))}};
    }), {drogon::Get});
    const auto parseRuleText = [](const std::string& content) {
        auto pack = json::parse(content, nullptr, false);
        if (pack.is_discarded()) throw std::runtime_error("内容不是合法 JSON");
        if (!pack.is_object()) throw std::runtime_error("规则应为 JSON 对象");
        if (content.size() > rule_pack::kMaxPackBytes) throw std::runtime_error("规则文件不能超过 1 MiB");
        return pack;
    };
    app.registerHandler("/api/rules/upload", handle([body, name, exists, parseRuleText, reloadRules](const Request& request) {
        std::lock_guard<std::mutex> lock(transactions);
        const auto value = body(request);
        auto file = name(value, "filename");
        const auto content = value.value("content", std::string());
        parseRuleText(content);
        if (!library::endsWith(file, ".json")) file += ".json";
        const auto path = fs::path("data/rules") / library::path(file);
        if (!value.value("overwrite", true) && (exists(path) || exists(library::path(u8str(path) + kDisabled)))) throw std::runtime_error("同名规则文件已存在");
        std::error_code ec;
        fs::remove(library::path(u8str(path) + kDisabled), ec);   // 重新导入已停用的规则时不留两份
        library::writeFile(path, content);
        return json{{"loaded", reloadRules()}, {"file", file}};
    }), {drogon::Post});
    app.registerHandler("/api/rules/save", handle([body, name, exists, locate, parseRuleText, reloadRules](const Request& request) {
        std::lock_guard<std::mutex> lock(transactions);
        const auto value = body(request);
        const auto content = value.value("content", std::string());
        parseRuleText(content);
        fs::path path = fs::path("data/rules") / library::path(name(value, "file"));
        if (!value.value("folder", std::string()).empty()) path = locate(value);
        else if (const auto legacy = fs::path("rules") / path.filename(); !exists(path) && exists(legacy)) path = legacy;
        library::writeFile(path, content);
        return json{{"loaded", reloadRules()}};
    }), {drogon::Put});
    app.registerHandler("/api/rules/delete", handle([body, name, exists, reloadRules](const Request& request) {
        std::lock_guard<std::mutex> lock(transactions);
        const auto file = name(body(request), "file");
        if (CommandRouter::isBuiltinRulePack(file)) throw std::runtime_error("内置规则不可删除");
        auto path = fs::path("data/rules") / library::path(file);
        if (!exists(path)) path = fs::path("rules") / library::path(file);
        if (!exists(path)) throw std::runtime_error("未找到该规则文件");
        fs::remove(path);
        return json{{"loaded", reloadRules()}};
    }), {drogon::Post});
    app.registerHandler("/api/rules/toggle", handle([body, name, exists, reloadRules](const Request& request) {
        std::lock_guard<std::mutex> lock(transactions);
        const auto value = body(request);
        const bool enable = value.value("enabled", true);
        const auto base = library::path(CommandRouter::ruleBaseFile(name(value, "file")));
        const auto off = library::path(u8str(base) + kDisabled);
        // 随包规则复制到用户目录后再停用，更新程序时不会恢复。
        if (!exists("data/rules" / base) && !exists("data/rules" / off) && !exists("rules" / base) && !exists("rules" / off) && exists("i18n/rules" / base)) {
            fs::create_directories("data/rules");
            fs::copy_file("i18n/rules" / base, "data/rules" / base);
        }
        for (const char* dir : {"data/rules", "rules"}) {
            const auto from = fs::path(dir) / (enable ? off : base), to = fs::path(dir) / (enable ? base : off);
            if (exists(from)) { fs::rename(from, to); break; }
            if (exists(to)) break;
        }
        return json{{"loaded", reloadRules()}};
    }), {drogon::Post});
    app.registerHandler("/api/rules/inspect", handle([body](const Request& request) {
        const auto value = body(request);
        const auto data = value.value("data", std::string());
        const auto text = data.empty() ? value.value("text", std::string()) : library::decodeUpload(data);
        if (text.empty()) throw std::runtime_error("内容为空");
        return library::inspect(text, value.value("filename", std::string()));
    }), {drogon::Post});
    app.registerHandler("/api/rules/share", handle([locate](const Request& request) {
        const auto pack = json::parse(library::readFile(locate({{"file", request->getParameter("file")}, {"folder", request->getParameter("folder")}})));
        const auto code = rule_pack::encodeShare(pack);
        if (code.empty()) throw std::runtime_error("规则过大，无法生成分享码");
        return json{{"code", code}, {"filename", CommandRouter::ruleBaseFile(request->getParameter("file"))}, {"content", pack.dump(2)}};
    }), {drogon::Get});
    app.registerHandler("/api/rules/starters", handle([&i18n](const Request& request) {
        const auto lang = request->getParameter("lang");
        const auto locale = localeFromString(lang.empty() ? "zh-Hans" : lang);
        json out = json::array();
        for (const auto& kind : rule_pack::starterKinds())
            out.push_back({{"kind", kind}, {"content", rule_pack::starter(kind, [&](const std::string& key) { return i18n.tr(locale, "rule.starter." + key); }).dump(2)}});
        return json{{"starters", out}};
    }), {drogon::Get});
    app.registerHandler("/api/rules/test", handle([&router, body, parseRuleText](const Request& request) {
        const auto value = body(request);
        std::map<std::string, int> attributes;
        if (value.contains("attrs") && value["attrs"].is_object())
            for (const auto& [key, number] : value["attrs"].items()) if (number.is_number()) attributes[key] = number.get<int>();
        const auto pack = parseRuleText(value.value("content", std::string()));
        const auto lang = value.value("lang", std::string("zh-Hans"));
        const auto result = router.testRulePack(localeFromString(lang), pack, value.value("command", std::string()), attributes, value.value("nick", std::string()));
        return json{{"matched", result.matched}, {"reply", result.reply}, {"status", result.status}, {"error", result.error}, {"changes", result.changes}};
    }), {drogon::Post});

    // ── 规则包（data/rulepacks/<包>/）──
    app.registerHandler("/api/rulepacks", handle([bundleList](const Request&) { return bundleList(); }), {drogon::Get});
    app.registerHandler("/api/rulepacks/export", handle([name, exists](const Request& request) {
        const auto folder = name({{"folder", request->getParameter("folder")}}, "folder");
        const auto dir = library::path("data/rulepacks/" + folder);
        if (!exists(dir)) throw std::runtime_error("规则包不存在");
        const auto bytes = library::exportBundle(dir);
        return json{{"filename", CommandRouter::ruleBaseFile(folder) + ".zip"},
            {"data", drogon::utils::base64Encode(reinterpret_cast<const unsigned char*>(bytes.data()), bytes.size())}};
    }), {drogon::Get});
    app.registerHandler("/api/rulepacks/upload", handle([body, exists, bundleList, reloadBundles, &jsMod, &luaMod](const Request& request) {
        std::lock_guard<std::mutex> lock(transactions);
        const auto value = body(request);
        const auto pack = library::stage(library::decodeUpload(value.value("content", std::string())), value.value("filename", std::string("pack.zip")));
        const auto old = library::installed(pack->folder);
        const auto enabled = library::path("data/rulepacks/" + pack->folder), disabled = library::path("data/rulepacks/" + pack->folder + kDisabled);
        const bool present = exists(enabled) || exists(disabled);
        if (present && !value.value("overwrite", false)) throw std::runtime_error("同标识规则包已存在");
        for (const auto& owner : library::keyOwners(pack->keys, {}, pack->folder))
            throw std::runtime_error("激活键 .set " + owner["key"].get<std::string>() + " 已被「" + owner["owner"].get<std::string>() + "」使用");
        const auto same = [](const std::string& a, const std::string& b) { return utils::toLower(a) == utils::toLower(b); };
        const auto ownPlugin = [&](const std::string& id) { return old && std::find(old->pluginIds.begin(), old->pluginIds.end(), id) != old->pluginIds.end(); };
        for (const auto& file : pack->js) if (!ownPlugin("js:" + file))
            for (const auto& plugin : jsMod.listAll()) if (same(CommandRouter::ruleBaseFile(plugin.file), file)) throw std::runtime_error("JS 插件文件名冲突：" + file);
        for (const auto& mod : pack->lua) if (!ownPlugin("lua:" + mod))
            for (const auto& other : luaMod.mods()) if (same(other.name, mod)) throw std::runtime_error("Lua 模组名称冲突：" + mod);

        // 更新时先移走旧版本，加载失败再换回来。
        const auto trash = library::path("data/.rulepack-trash-" + library::nextTag());
        const auto previous = exists(disabled) ? disabled : enabled;
        if (present) fs::rename(previous, trash);
        std::error_code ec;
        fs::rename(pack->source, previous, ec);
        if (ec) { ec.clear(); fs::copy(pack->source, previous, fs::copy_options::recursive, ec); }
        const auto error = ec ? ec.message() : reloadBundles();
        if (!error.empty()) {
            fs::remove_all(previous, ec);
            if (present) fs::rename(trash, previous, ec);
            reloadBundles();
            throw std::runtime_error("规则包加载失败，已恢复原状：" + error);
        }
        fs::remove_all(trash, ec);
        return bundleList();
    }), {drogon::Post});
    app.registerHandler("/api/rulepacks/toggle", handle([body, name, exists, bundleList, reloadBundles](const Request& request) {
        std::lock_guard<std::mutex> lock(transactions);
        const auto value = body(request);
        const bool enable = value.value("enabled", true);
        const auto base = CommandRouter::ruleBaseFile(name(value, "folder"));
        const auto on = library::path("data/rulepacks/" + base), off = library::path("data/rulepacks/" + base + kDisabled);
        const auto& from = enable ? off : on;
        const auto& to = enable ? on : off;
        if (!exists(from)) throw std::runtime_error("规则包不存在或状态已改变");
        if (exists(to)) throw std::runtime_error("目标状态目录已存在，未执行覆盖");
        fs::rename(from, to);
        if (const auto error = reloadBundles(); !error.empty()) {
            std::error_code ec;
            fs::rename(to, from, ec);
            reloadBundles();
            throw std::runtime_error("重新加载失败，已恢复原状：" + error);
        }
        return bundleList();
    }), {drogon::Post});
    app.registerHandler("/api/rulepacks/delete", handle([body, name, exists, bundleList, reloadBundles](const Request& request) {
        std::lock_guard<std::mutex> lock(transactions);
        const auto target = library::path("data/rulepacks/" + name(body(request), "folder"));
        if (!exists(target)) throw std::runtime_error("规则包不存在");
        const auto trash = library::path("data/.rulepack-trash-" + library::nextTag());
        std::error_code ec;
        fs::rename(target, trash);
        if (const auto error = reloadBundles(); !error.empty()) {
            fs::rename(trash, target, ec);
            reloadBundles();
            throw std::runtime_error("重新加载失败，删除已撤销：" + error);
        }
        fs::remove_all(trash, ec);
        if (ec) DICE_LOG_WARN("规则包暂存目录清理失败：{}", ec.message());
        return bundleList();
    }), {drogon::Post});
}

}  // namespace dice
