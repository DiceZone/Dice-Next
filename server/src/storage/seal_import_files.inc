// Included by seal_import.h: 牌堆、帮助文档、图片、敏感词、插件、规则模板与扩展包。

inline std::string withoutBom(std::string text) { if (text.rfind("\xEF\xBB\xBF", 0) == 0) text.erase(0, 3); return text; }
inline std::string safeName(std::string name) {
    for (char& c : name) if (static_cast<unsigned char>(c) < 32 || std::string("/\\:*?\"<>|").find(c) != std::string::npos) c = '-';
    while (!name.empty() && (name.front() == '.' || name.front() == ' ')) name.erase(0, 1);
    return legacyv2::utf8Truncate(name, 150);
}
/// 子目录并进文件名：怪谈/一.json → 怪谈-一.json；自动解压出来的「_名称.deck」目录去掉记号。
inline std::string flatName(const fs::path& relative) {
    std::string out;
    for (const auto& part : relative) {
        auto name = res::utf8(part);
        if (name.size() > 6 && name.front() == '_' && name.ends_with(".deck")) name = name.substr(1, name.size() - 6);
        out += (out.empty() ? "" : "-") + name;
    }
    return safeName(out);
}
inline void put(ImportResult& result, const fs::path& target, const std::string& bytes, const std::string& label, bool overwrite) {
    std::error_code ec;
    if (fs::exists(target, ec)) {
        if (readFile(target) == bytes) { legacyResourceDetail(result, label, "success", "相同文件已存在"); return; }
        if (!overwrite) { legacyResourceDetail(result, label, "skipped", "保留已有文件；未授权覆盖"); return; }
    }
    const auto error = res::writeFile(target, bytes);
    legacyResourceDetail(result, label, error.empty() ? "success" : "failed", error);
}
template<class Each>
void eachFile(const fs::path& root, const fs::path& directory, ImportResult& result, Each&& each) {
    std::error_code ec;
    if (!fs::is_directory(directory, ec)) return;
    res::walk(root, directory, [&](const fs::path& path) {
        const auto label = res::utf8(path.lexically_relative(root));
        try { each(path, label); }
        catch (const std::exception& error) { legacyResourceDetail(result, label, "failed", error.what()); }
    }, [&](const auto& path, const auto& reason) { legacyResourceDetail(result, res::utf8(path.lexically_relative(root)), "failed", reason); });
}

// ─── 图片与其他媒体 ──────────────────────────────────────────

/// 两边都用 data/images 作为图片目录，放在相同位置后文案里的 [图:data/images/…] 继续有效。
inline void importMedia(const fs::path& root, const fs::path& path, const std::string& destination, const std::string& reference,
                        const std::string& label, const ImportOptions& opts, ImportResult& result) {
    if (image_resources::imageExtension(path)) if (const auto resources = image_resources::current()) {
        const auto image = resources->importFile(root, path, destination);
        const auto stored = image["path"].get<std::string>();
        if (reference != "data/images/" + stored) {
            if (stored != destination && reference == "data/images/" + destination)
                legacyResourceDetail(result, label, "preserved", "已有同名的另一张图片，迁入的图片改名为 " + stored + "；引用它的回复需要更改路径");
            else resources->addAlias(reference, stored);
        }
        legacyResourceDetail(result, label, "success");
        return;
    }
    put(result, fs::path("data/images") / res::fromUtf8(destination), readFile(path), label, opts.overwrite);
}
inline ImportResult importImages(const fs::path& data, const ImportOptions& opts) {
    ImportResult result;
    const auto directory = data / "images";
    eachFile(data, directory, result, [&](const fs::path& path, const std::string& label) {
        if (!res::mediaFile(path) && !image_resources::imageExtension(path)) return;
        const auto relative = res::utf8(path.lexically_relative(directory));
        importMedia(data, path, relative, "data/images/" + relative, label, opts, result);
    });
    return result;
}

// ─── 牌堆 ────────────────────────────────────────────────────

inline void importDeckDirectory(const fs::path& root, const fs::path& directory, const std::string& prefix, const Source& source,
                                const ImportOptions& opts, ImportResult& result, int depth = 0) {
    eachFile(root, directory, result, [&](const fs::path& path, const std::string& label) {
        const auto relative = path.lexically_relative(directory);
        const auto name = res::utf8(path.filename()), extension = res::lowerExtension(path);
        const auto folders = lower("/" + res::utf8(relative.parent_path()) + "/");
        if (extension == ".deck") {   // 压缩牌堆；海豹解压过的目录会另外读到
            if (fs::is_directory(path.parent_path() / res::fromUtf8("_" + name)) || depth > 0) return;
            const auto unpacked = source.scratch("deck-" + res::hash(label));
            if (const auto done = backup::zipExtract(path, unpacked); done.exitCode != 0) { legacyResourceDetail(result, label, "failed", "无法解压牌堆：" + done.output); return; }
            importDeckDirectory(unpacked, unpacked, prefix + flatName(relative.parent_path() / path.stem()) + "-", source, opts, result, depth + 1);
            return;
        }
        if (res::mediaFile(path)) {
            const auto place = res::utf8(relative);
            importMedia(root, path, "deck/seal/" + res::utf8(res::fromUtf8(prefix) / relative), "data/decks/" + place, label, opts, result);
            return;
        }
        if (name == "info.yaml" || name.front() == '.' || folders.find("/assets/") != std::string::npos || folders.find("/images/") != std::string::npos) return;
        if (!extension.empty() && !deck_files::isDeckFilename(name)) return;
        auto text = withoutBom(readFile(path));
        if (!res::validUtf8(text)) text = legacy2::gbkToUtf8(text);
        auto target = prefix + flatName(relative);
        try {
            if (extension.empty()) {
                try { text = deck_files::parseDeck("deck.json", text).dump(2); }
                catch (const std::exception&) { text = deck_files::parseDeck("deck.yaml", text).dump(2); }
                target += ".json";
            } else deck_files::parseDeck(name, text);
        } catch (const std::exception& error) { legacyResourceDetail(result, label, "skipped", std::string("牌堆无法读取：") + error.what()); return; }
        if (!deck_files::isSafeDeckFilename(target)) { legacyResourceDetail(result, label, "skipped", "文件名不能用作牌堆名称"); return; }
        put(result, fs::path("data/decks") / res::fromUtf8(target), text, label, opts.overwrite);
    });
}

// ─── 帮助文档 ────────────────────────────────────────────────

/// 只读取帮助文档需要的部分：各工作表的文字单元格。
class Workbook {
public:
    struct Sheet { std::string name; std::vector<std::vector<std::string>> rows; };
    explicit Workbook(const fs::path& file) {
        const auto read = [&](const std::string& name) {
            auto part = backup::zipRead(file, name);
            return part.exitCode == 0 ? std::move(part.output) : std::string();
        };
        elements(read("xl/sharedStrings.xml"), "si", [&](const std::string&, const std::string& body) { shared_.push_back(texts(body)); });
        std::map<std::string, std::string> targets;
        elements(read("xl/_rels/workbook.xml.rels"), "Relationship", [&](const std::string& attributes, const std::string&) {
            targets[attribute(attributes, "Id")] = attribute(attributes, "Target");
        });
        elements(read("xl/workbook.xml"), "sheet", [&](const std::string& attributes, const std::string&) {
            auto target = targets[attribute(attributes, "r:id")];
            if (target.empty()) return;
            const auto xml = read(target.front() == '/' ? target.substr(1) : "xl/" + target);
            if (!xml.empty()) sheets.push_back({attribute(attributes, "name"), rows(xml)});
        });
        if (sheets.empty()) throw std::runtime_error("表格文件中没有可读取的工作表");
    }
    std::vector<Sheet> sheets;
private:
    static std::string decode(const std::string& text) {
        std::string out;
        for (size_t i = 0; i < text.size(); ++i) {
            const auto end = text[i] == '&' ? text.find(';', i) : std::string::npos;
            if (end == std::string::npos || end - i > 10) { out += text[i]; continue; }
            const auto name = text.substr(i + 1, end - i - 1);
            static const std::map<std::string, std::string> named{{"amp", "&"}, {"lt", "<"}, {"gt", ">"}, {"quot", "\""}, {"apos", "'"}};
            if (const auto it = named.find(name); it != named.end()) out += it->second;
            else if (name.size() > 1 && name[0] == '#') {
                unsigned long code = 0;
                try { code = name[1] == 'x' ? std::stoul(name.substr(2), nullptr, 16) : std::stoul(name.substr(1)); } catch (...) {}
                if (code >= 0x10000 && code < 0x110000) { out += static_cast<char>(0xF0 | (code >> 18)); out += static_cast<char>(0x80 | ((code >> 12) & 63)); out += static_cast<char>(0x80 | ((code >> 6) & 63)); out += static_cast<char>(0x80 | (code & 63)); }
                else if (code >= 0x800) { out += static_cast<char>(0xE0 | (code >> 12)); out += static_cast<char>(0x80 | ((code >> 6) & 63)); out += static_cast<char>(0x80 | (code & 63)); }
                else if (code >= 0x80) { out += static_cast<char>(0xC0 | (code >> 6)); out += static_cast<char>(0x80 | (code & 63)); }
                else if (code) out += static_cast<char>(code);
            }
            i = end;
        }
        return out;
    }
    static std::string attribute(const std::string& attributes, const std::string& name) {
        const auto at = (" " + attributes).find(" " + name + "=\"");
        if (at == std::string::npos) return {};
        const auto begin = at + name.size() + 2, end = attributes.find('"', begin);
        return end == std::string::npos ? std::string() : decode(attributes.substr(begin, end - begin));
    }
    template<class Each> static void elements(const std::string& xml, const std::string& tag, Each&& each) {
        const std::string open = "<" + tag, close = "</" + tag + ">";
        for (size_t at = 0; (at = xml.find(open, at)) != std::string::npos;) {
            const auto after = at + open.size();
            if (after >= xml.size() || std::string(" \t\r\n/>").find(xml[after]) == std::string::npos) { at = after; continue; }
            const auto head = xml.find('>', after);
            if (head == std::string::npos) return;
            const auto attributes = trim(xml.substr(after, head - after - (xml[head - 1] == '/' ? 1 : 0)));
            if (xml[head - 1] == '/') { each(attributes, std::string()); at = head + 1; continue; }
            const auto end = xml.find(close, head);
            if (end == std::string::npos) return;
            each(attributes, xml.substr(head + 1, end - head - 1));
            at = end + close.size();
        }
    }
    static std::string texts(const std::string& body) {
        std::string out, plain = body;
        for (size_t at = 0; (at = plain.find("<rPh", at)) != std::string::npos;) {   // 注音不算内容
            const auto end = plain.find("</rPh>", at);
            plain.erase(at, end == std::string::npos ? std::string::npos : end + 6 - at);
        }
        elements(plain, "t", [&](const std::string&, const std::string& text) { out += decode(text); });
        return out;
    }
    std::vector<std::vector<std::string>> rows(const std::string& xml) const {
        std::vector<std::vector<std::string>> out;
        elements(xml, "row", [&](const std::string&, const std::string& body) {
            std::vector<std::string> cells;
            elements(body, "c", [&](const std::string& attributes, const std::string& cell) {
                size_t column = 0;
                for (const char c : attribute(attributes, "r")) { if (c < 'A' || c > 'Z') break; column = column * 26 + static_cast<size_t>(c - 'A' + 1); }
                if (!column) column = cells.size() + 1;
                if (column > 256) return;
                if (cells.size() < column) cells.resize(column);
                std::string value;
                elements(cell, "v", [&](const std::string&, const std::string& text) { value = decode(text); });
                if (attribute(attributes, "t") == "s") {
                    size_t index = shared_.size();
                    try { index = std::stoul(value); } catch (...) {}
                    value = index < shared_.size() ? shared_[index] : std::string();
                } else if (attribute(attributes, "t") == "inlineStr") value = texts(cell);
                cells[column - 1] = value;
            });
            out.push_back(std::move(cells));
        });
        return out;
    }
    std::vector<std::string> shared_;
};

/// 海豹的表格帮助：Key、一列或多列 Synonym、Content……；同义词写成指向主词条的别名。
inline json sheetHelp(const Workbook::Sheet& sheet) {
    json entries = json::object();
    if (sheet.rows.empty()) return entries;
    const auto& head = sheet.rows.front();
    size_t content = 0;
    while (content < head.size() && lower(trim(head[content])) != "content") ++content;
    if (head.empty() || lower(trim(head[0])) != "key" || content == head.size()) throw std::runtime_error("工作表「" + sheet.name + "」的表头不是海豹的帮助格式");
    for (size_t i = 1; i < sheet.rows.size(); ++i) {
        const auto& row = sheet.rows[i];
        if (row.size() <= content || trim(row[0]).empty() || row[content].empty()) continue;
        const auto key = trim(row[0]);
        entries[key] = row[content];
        for (size_t at = 1; at < content; ++at) if (const auto name = trim(row[at]); !name.empty() && name != key && !entries.contains(name)) entries[name] = "&" + key;
    }
    return entries;
}

inline int importHelpDirectory(const fs::path& root, const fs::path& directory, const std::string& prefix, const ImportOptions& opts, ImportResult& result) {
    // 海豹自带的规则速查多数已随 DiceNext 附带，内容相同的词条不再重复。
    std::map<std::string, std::string> known;
    const fs::path target = "data/helpdoc", mine = target / "seal";
    std::error_code ec;
    if (fs::is_directory(target, ec)) for (fs::recursive_directory_iterator it(target, ec), end; !ec && it != end; it.increment(ec)) {
        if (it->path() == mine) { it.disable_recursion_pending(); continue; }
        std::error_code entryError;
        if (!it->is_regular_file(entryError) || res::lowerExtension(it->path()) != ".json") continue;
        const auto value = json::parse(readFile(it->path()), nullptr, false, true);
        if (value.is_object() && value.contains("helpdoc") && value["helpdoc"].is_object())
            for (const auto& [key, text] : value["helpdoc"].items()) if (text.is_string()) known[key] = text.get<std::string>();
    }
    int imported = 0;
    const auto save = [&](json document, const std::string& name, const std::string& label) {
        json fresh = json::object();
        for (const auto& [key, text] : document["helpdoc"].items()) {
            if (!text.is_string() || key.empty()) continue;
            if (const auto it = known.find(key); it == known.end() || it->second != text.get<std::string>()) fresh[key] = text;
        }
        if (fresh.empty()) { legacyResourceDetail(result, label, "success", "内容与 DiceNext 自带的帮助相同"); return; }
        document["helpdoc"] = std::move(fresh);
        const auto before = result.success;
        put(result, mine / res::fromUtf8(name + ".json"), document.dump(2), label, opts.overwrite);
        if (result.success > before) imported += static_cast<int>(document["helpdoc"].size());
    };
    eachFile(root, directory, result, [&](const fs::path& path, const std::string& label) {
        const auto relative = path.lexically_relative(directory);
        const auto extension = res::lowerExtension(path);
        if (res::utf8(relative).front() == '.' || res::utf8(path.filename()).front() == '~') return;
        const auto name = prefix + flatName(fs::path(relative).replace_extension());
        if (extension == ".json") {
            auto value = json::parse(withoutBom(readFile(path)), nullptr, false, true);
            if (!value.is_object() || !value.contains("helpdoc") || !value["helpdoc"].is_object()) { legacyResourceDetail(result, label, "skipped", "不是海豹的帮助文档格式"); return; }
            if (!value.contains("mod") || !value["mod"].is_string()) value["mod"] = res::utf8(path.stem());
            save(std::move(value), name, label);
        } else if (extension == ".xlsx") {
            for (const auto& sheet : Workbook(path).sheets) {
                if (sheet.rows.empty()) continue;
                save({{"mod", sheet.name}, {"brief", res::utf8(path.stem())}, {"helpdoc", sheetHelp(sheet)}}, name + "-" + safeName(sheet.name), label + "/" + sheet.name);
            }
        } else if (path.filename() == "help_config.yaml") {
            const auto config = yamlJson(YAML::Load(readFile(path)));
            if (config.is_object() && config.contains("aliases") && config["aliases"].is_object() && !config["aliases"].empty())
                legacyResourceDetail(result, label, "preserved", "帮助分组的别名没有对应的设置，未导入");
        }
    });
    return imported;
}

// ─── 敏感词 ──────────────────────────────────────────────────

inline int importCensor(ConfigManager& cfg, const fs::path& data, bool enabled, ImportResult& result) {
    auto current = cfg.get<json>("dice/censor", json{{"enabled", false}, {"words", json::object()}});
    if (!current.is_object()) current = json::object();
    if (!current.contains("words") || !current["words"].is_object()) current["words"] = json::object();
    auto& words = current["words"];
    static const std::map<std::string, int> levels{{"ignore", 0}, {"notice", 1}, {"caution", 2}, {"warning", 3}, {"danger", 4}};
    int imported = 0, overflow = 0;
    eachFile(data, data / "censor", result, [&](const fs::path& path, const std::string& label) {
        int count = 0;
        const auto add = [&](std::string word, int level) {
            word = trim(word);
            if (!level || !censor::validRuleWord(word)) return;   // 忽略级在海豹中没有作用
            if (words.contains(word)) return;
            if (words.size() >= 5000) { ++overflow; return; }
            words[word] = level; ++count;
        };
        const auto extension = res::lowerExtension(path);
        if (extension == ".toml") {
            const auto text = withoutBom(readFile(path));
            const auto document = toml::parse(text);
            if (const auto* table = document["words"].as_table()) for (const auto& [key, value] : *table) {
                const auto level = levels.find(lower(std::string(key.str())));
                if (level == levels.end() || !value.is_array()) continue;
                for (const auto& word : *value.as_array()) if (const auto item = word.value<std::string>()) add(*item, level->second);
            }
        } else if (extension == ".txt") {
            std::istringstream lines(withoutBom(readFile(path)));
            int level = 0;
            for (std::string line; std::getline(lines, line);) {
                line = trim(line);
                if (!line.empty() && line.front() == '#') { if (const auto it = levels.find(lower(line.substr(1))); it != levels.end()) level = it->second; }
                else add(line, level);
            }
        } else return;
        imported += count;
        legacyResourceDetail(result, label, "success", "导入 " + std::to_string(count) + " 个词");
    });
    if (overflow) legacyResourceDetail(result, "censor", "skipped", "敏感词最多 5000 条，另有 " + std::to_string(overflow) + " 条未导入");
    if (imported) {
        if (enabled) current["enabled"] = true;
        cfg.set("dice/censor", current);
        if (!cfg.save()) throw std::runtime_error("无法保存敏感词设置");
    }
    return imported;
}

// ─── JS 插件、存储与配置 ─────────────────────────────────────

inline std::string scriptHeader(const std::string& source, const std::string& field) {
    std::smatch match;
    const std::regex line("//\\s*@" + field + "[ \\t]+([^\\r\\n]*)");
    const auto head = source.substr(0, 4096);
    return std::regex_search(head, match, line) ? trim(match[1].str()) : std::string();
}

inline void importScripts(Context& ctx, const fs::path& root, const fs::path& directory, const std::string& prefix,
                          const std::set<std::string>& disabled, ImportResult& result) {
    const auto target = res::fromUtf8(ctx.hooks.pluginDir);
    std::map<std::string, std::string> installed;   // @name → 文件
    std::error_code ec;
    if (fs::is_directory(target, ec)) for (const auto& entry : fs::directory_iterator(target, ec)) {
        std::error_code entryError;
        if (!entry.is_regular_file(entryError)) continue;
        if (const auto name = scriptHeader(readFile(entry.path()), "name"); !name.empty()) installed[name] = res::utf8(entry.path().filename());
    }
    eachFile(root, directory, result, [&](const fs::path& path, const std::string& label) {
        const auto relative = path.lexically_relative(directory);
        const auto extension = res::lowerExtension(path);
        if ((extension != ".js" && extension != ".ts") || res::utf8(relative).rfind("_builtin/", 0) == 0) return;
        const auto source = readFile(path);
        const auto name = scriptHeader(source, "name");
        ctx.plugins.insert(name.empty() ? res::utf8(path.stem()) : name);
        auto file = prefix + flatName(relative);
        if (disabled.count(name)) file += ".disabled";
        if (const auto it = installed.find(name); !name.empty() && it != installed.end() && it->second != file && !ctx.opts.overwrite) {
            legacyResourceDetail(result, label, "skipped", "已安装同名插件 " + it->second); return;
        }
        put(result, target / res::fromUtf8(file), source, label, ctx.opts.overwrite);
        if (extension == ".ts") legacyResourceDetail(result, label, "preserved", "TypeScript 插件由 DiceNext 载入时转换，请在插件页确认能否运行");
    });
}

/// buntdb 的追加日志：*N、$长度、内容，与 Redis 协议相同。
inline std::map<std::string, std::string> readBunt(const std::string& bytes) {
    std::map<std::string, std::string> values;
    size_t at = 0;
    const auto number = [&](char mark) -> std::optional<size_t> {
        if (at >= bytes.size() || bytes[at] != mark) return std::nullopt;
        const auto end = bytes.find("\r\n", at);
        if (end == std::string::npos || end == at + 1 || end - at > 12) return std::nullopt;
        const auto digits = bytes.substr(at + 1, end - at - 1);
        if (digits.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
        at = end + 2;
        return std::stoull(digits);
    };
    while (at < bytes.size()) {
        const auto parts = number('*');
        if (!parts || *parts > 16) break;
        std::vector<std::string> command;
        for (size_t i = 0; i < *parts; ++i) {
            const auto size = number('$');
            if (!size || at + *size + 2 > bytes.size()) return values;   // 最后一条没写完时保留前面的
            command.push_back(bytes.substr(at, *size)); at += *size + 2;
        }
        const auto name = command.empty() ? std::string() : lower(command[0]);
        if (name == "set" && command.size() >= 3) values[command[1]] = command[2];
        else if (name == "del" && command.size() >= 2) values.erase(command[1]);
        else if (name == "flushdb") values.clear();
    }
    return values;
}

inline int importPluginData(Context& ctx, const fs::path& dice, ImportResult& result) {
    static const std::set<std::string> builtin{"coc7", "dnd5e", "fun", "reply", "log", "deck", "story", "exp", "core", "help", "_ship"};
    Notes notes;
    int imported = 0;
    const auto store = [&](const std::string& key, const std::string& value, const std::string& label) {
        if (putVariable(ctx, key, value)) ++imported;
        else notes.add(ctx.hooks.kvSet ? "已有不同的内容，保留现有数据" : "插件存储不可用，未导入", label, "skipped");
    };
    const auto extensions = dice / "extensions";
    std::error_code ec;
    if (fs::is_directory(extensions, ec)) for (const auto& entry : fs::directory_iterator(extensions, ec)) {
        const auto name = res::utf8(entry.path().filename());
        const auto file = entry.path() / "storage.db";
        std::error_code entryError;
        if (builtin.count(name) || !fs::is_regular_file(file, entryError) || !res::safePath(dice, file)) continue;
        for (const auto& [key, value] : readBunt(readFile(file))) store("ext:" + name + ":" + key, value, name + "/" + key);
    }
    const auto file = dice / "configs" / "plugin-configs.json";
    if (fs::is_regular_file(file, ec) && res::safePath(dice, file)) {
        const auto plugins = json::parse(readFile(file), nullptr, false);
        if (!plugins.is_object()) legacyResourceDetail(result, "configs/plugin-configs.json", "failed", "插件配置文件格式错误");
        else for (const auto& [name, plugin] : plugins.items()) {
            if (!plugin.is_object() || !plugin.contains("configs") || !plugin["configs"].is_object()) continue;
            for (const auto& [key, item] : plugin["configs"].items()) {
                if (!item.is_object() || !item.contains("value") || item["value"].is_null()) continue;
                const auto& value = item["value"];
                store("cfg:" + name + ":" + key, value.is_boolean() ? (value.get<bool>() ? "1" : "0") : value.is_string() ? value.get<std::string>() : value.dump(), name + "/" + key);
            }
        }
    }
    notes.flush(result);
    return imported;
}

// ─── 规则模板 ────────────────────────────────────────────────

/// 海豹的规则模板 → data/rules/*.json：别名、默认值、可直接计算的公式与 .set 设定。
inline void importTemplates(const fs::path& root, const fs::path& directory, const ImportOptions& opts, ImportResult& result) {
    eachFile(root, directory, result, [&](const fs::path& path, const std::string& label) {
        const auto extension = res::lowerExtension(path);
        if (extension != ".yaml" && extension != ".yml" && extension != ".json") return;
        const auto source = extension == ".json" ? json::parse(withoutBom(readFile(path))) : yamlJson(YAML::Load(readFile(path)));
        const auto text = [](const json& value, const char* key) { return value.is_object() && value.contains(key) && value[key].is_string() ? value[key].get<std::string>() : std::string(); };
        const auto part = [](const json& value, const char* key) { return value.is_object() && value.contains(key) ? value[key] : json(); };
        const auto name = text(source, "name");
        if (name.empty() || !source.contains("attrs")) { legacyResourceDetail(result, label, "skipped", "不是海豹的规则模板"); return; }
        if (const auto key = lower(name); key == "coc7" || key == "dnd5e") { legacyResourceDetail(result, label, "preserved", "使用 DiceNext 自带的同名规则"); return; }
        json rule{{"name", name}, {"fullName", text(source, "fullName").empty() ? name : text(source, "fullName")}, {"version", text(source, "version")}};
        std::string authors;
        for (const auto& author : part(source, "authors")) if (author.is_string()) authors += (authors.empty() ? "" : " / ") + author.get<std::string>();
        rule["author"] = authors;
        const auto attrs = part(source, "attrs"), set = part(part(source, "commands"), "set");
        json defaults = json::object(), computed = json::object(), alias = json::object();
        if (const auto values = part(attrs, "defaults"); values.is_object()) for (const auto& [key, value] : values.items()) {
            if (value.is_number_integer()) defaults[key] = value;
            else if (value.is_string()) try { defaults[key] = std::stoi(value.get<std::string>()); } catch (...) {}
        }
        std::string skipped;
        if (const auto values = part(attrs, "defaultsComputed"); values.is_object()) for (const auto& [key, value] : values.items()) {
            const auto formula = value.is_string() ? trim(value.get<std::string>()) : std::string();
            // 只有四则运算与属性名能直接沿用；含条件、函数或语句的公式留给骰主改写。
            if (!formula.empty() && formula.find_first_of("?:;{}[]=<>!&|'\"`$.,\n") == std::string::npos) computed[key] = formula;
            else skipped += (skipped.empty() ? "" : "、") + key;
        }
        if (const auto values = part(source, "alias"); values.is_object()) for (const auto& [key, list] : values.items()) if (list.is_array()) alias[key] = list;
        rule["defaults"] = defaults; rule["computed"] = computed; rule["alias"] = alias;
        int sides = 0;
        const auto diceSides = part(set, "diceSides");
        try { sides = diceSides.is_number_integer() ? diceSides.get<int>() : std::stoi(diceSides.is_string() ? diceSides.get<std::string>() : "0"); } catch (...) {}
        json keys = json::array();
        for (const auto& key : part(set, "keys")) if (key.is_string()) keys.push_back(key);
        if (keys.empty()) keys.push_back(name);
        rule["set"] = {{"keys", keys}, {"diceSides", sides}};
        put(result, fs::path("data/rules") / res::fromUtf8(safeName(name) + ".json"), rule.dump(2), label, opts.overwrite);
        if (!skipped.empty()) legacyResourceDetail(result, label, "preserved", "以下公式使用了 DiceScript 语法，未导入：" + skipped);
        if (!text(source, "initScript").empty()) legacyResourceDetail(result, label, "preserved", "模板的初始化脚本未导入");
    });
}

// ─── 扩展包 ──────────────────────────────────────────────────

struct Package { std::string id; fs::path directory; };
/// 解压已启用的 .sealpack，返回各包的内容目录。
inline std::vector<Package> openPackages(const Source& source, ImportResult& result) {
    std::vector<Package> out;
    const auto directory = source.data / "packages";
    const auto state = parseObject(readFile(directory / "packages.json"));
    const auto packages = state.value("packages", json::object());
    eachFile(source.data, directory, result, [&](const fs::path& path, const std::string& label) {
        if (res::lowerExtension(path) != ".sealpack") return;
        const auto manifest = backup::zipRead(path, "manifest.toml");
        const auto info = backup::zipRead(path, "info.toml");
        const auto text = manifest.exitCode == 0 ? manifest.output : info.output;
        std::string id;
        try { if (const auto value = toml::parse(text)["package"]["id"].value<std::string>()) id = *value; } catch (const toml::parse_error&) {}
        if (id.empty()) { legacyResourceDetail(result, label, "failed", "扩展包缺少有效的清单"); return; }
        if (packages.contains(id) && packages[id].is_object() && packages[id].value("state", std::string("enabled")) != "enabled") {
            legacyResourceDetail(result, label, "preserved", "扩展包在海豹中未启用，未导入"); return;
        }
        const auto target = source.scratch("package-" + res::hash(id));
        if (const auto done = backup::zipExtract(path, target); done.exitCode != 0) { legacyResourceDetail(result, label, "failed", "无法解压扩展包：" + done.output); return; }
        out.push_back({id, target});
        legacyResourceDetail(result, label, "success", "扩展包的内容已分别导入");
        if (packages.contains(id) && packages[id].is_object() && packages[id].contains("config") && !packages[id]["config"].empty())
            legacyResourceDetail(result, label, "preserved", "扩展包的自定义设置未导入，请在对应插件中重新设置");
    });
    std::sort(out.begin(), out.end(), [](const auto& a, const auto& b) { return a.id < b.id; });
    return out;
}
