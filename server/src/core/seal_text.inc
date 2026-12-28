// Included inside CommandRouter: 按海豹的写法求值文字模板。{…} 是 DiceScript 表达式，
// {% … %} 可以写多条语句，#{DRAW-牌堆} 抽牌，#{SPLIT} 分段；整段共用一组变量。

public:
    /// $m（个人）与 $g（群）变量的存取，由 JS 插件的持久化存储提供，两边共用同一份。
    using ScriptVarGet = std::function<std::optional<std::string>(const std::string& key)>;
    using ScriptVarSet = std::function<void(const std::string& key, const std::string& value)>;
    void setScriptVarStore(ScriptVarGet get, ScriptVarSet set) { scriptVarGet_ = std::move(get); scriptVarSet_ = std::move(set); }

    /// 存储里的文字还原成 DiceScript 的值：整数当数值，其余当文字。
    static std::string scriptValue(const std::string& text) {
        const size_t digits = !text.empty() && text[0] == '-' ? 1 : 0;
        const bool number = text.size() > digits && text.size() - digits <= 15
            && text.find_first_not_of("0123456789", digits) == std::string::npos && (text.size() - digits == 1 || text[digits] != '0');
        return number ? "{\"t\":0,\"v\":" + text + "}" : json{{"t", 2}, {"v", text}}.dump(-1, ' ', false, json::error_handler_t::replace);
    }
    /// 需要整段交给 DiceScript 的写法；只有简单变量或算式的模板用不到。
    static bool needsSealScript(const std::string& text) {
        if (text.find("{%") != std::string::npos || text.find("#{") != std::string::npos || text.find("###") != std::string::npos) return true;
        for (size_t open = text.find('{'); open != std::string::npos; open = text.find('{', open + 1)) {
            const size_t close = text.find('}', open);
            if (close == std::string::npos) return false;
            const auto token = text.substr(open + 1, close - open - 1);
            if (token.find_first_of("'\"`?=;,<>[") != std::string::npos) return true;
            if (const auto at = token.find('$'); at != std::string::npos
                && (at != 0 || token.find_first_of("+-*/%()& ") != std::string::npos)) return true;
        }
        return false;
    }

    struct SealText { bool ok = false; std::string text, error; std::map<std::string, std::string> stored; };
    /// @p temps 是 $t 变量的初值；没有给出的从上次求值留下的变量里取。
    SealText renderSealText(const Message& msg, std::string text, const std::map<std::string, std::string>& temps = {}) {
        SealText out;
        for (const auto* mark : {"#{SPLIT}", "###SPLIT###", "#{FormFeed}"})
            for (size_t at; (at = text.find(mark)) != std::string::npos;) text.replace(at, std::strlen(mark), "\f");
        for (const auto& [open, close] : {std::pair<std::string, std::string>{"#{DRAW-", "}"}, {"###DRAW-", "###"}})
            for (size_t at = 0; (at = text.find(open, at)) != std::string::npos;) {
                const size_t begin = at + open.size();
                size_t end = text.find(close, begin);
                if (end == std::string::npos) break;
                if (close == "}" && end + 1 < text.size() && text[begin] == '{' && text[end + 1] == '}') ++end;
                auto name = text.substr(begin, end - begin);
                if (name.find('{') != std::string::npos) if (auto inner = renderSealText(msg, name, temps); inner.ok) name = inner.text;
                const auto drawn = drawForTemplate(msg, name).value_or("<%未知牌组-" + name + "%>");
                text.replace(at, end + close.size() - at, drawn);
                at += drawn.size();
            }
        auto run = runDiceScript(msg, text, rollOptions(msg).defaultFaces, ScriptRun::kFormat, &temps);
        out.ok = run.ok; out.text = std::move(run.detail); out.error = std::move(run.error); out.stored = std::move(run.stored);
        return out;
    }

    /// 自定义回复勾选「海豹模板」时用：$t0、$t1… 是匹配到的内容。
    std::string renderSealReply(const Message& msg, const std::string& text, const std::vector<std::string>& groups) {
        auto temps = sealTempVars(msg);
        temps["$t0"] = scriptValue(groups.empty() ? msg.content : groups.front());
        for (size_t i = 1; i < groups.size() && i < 100; ++i) temps["$t" + std::to_string(i)] = scriptValue(groups[i]);
        auto out = renderSealText(msg, text, temps);
        if (out.ok) return out.text;
        DICE_LOG_WARN("海豹模板求值失败：{}", out.error);
        return text;
    }

    /// 与海豹 SetTempVars 同名的 $t 变量。
    std::map<std::string, std::string> sealTempVars(const Message& msg) const {
        std::map<std::string, std::string> vars;
        const auto str = [&](std::initializer_list<const char*> names, const std::string& value) {
            const auto encoded = json{{"t", 2}, {"v", value}}.dump(-1, ' ', false, json::error_handler_t::replace);
            for (const auto* name : names) vars[name] = encoded;
        };
        const auto number = [&](const char* name, long long value) { vars[name] = "{\"t\":0,\"v\":" + std::to_string(value) + "}"; };
        const bool group = msg.type != MessageType::kPrivate;
        const identity::SealAddress address{msg.platform, msg.selfId,
            msg.extra.is_object() ? msg.extra.value("guild_id", std::string()) : std::string(), msg.type == MessageType::kChannel};
        const auto name = replyNameOf(msg), nick = qqNickOf(msg);
        str({"$t玩家"}, nickWrap(name)); str({"$t玩家_RAW"}, name);
        str({"$tQQ昵称", "$t帐号昵称", "$t账号昵称"}, "<" + nick + ">");
        str({"$t帐号ID", "$t账号ID", "$tQQ"}, address.id(msg.senderId, false)); str({"$t帐号ID_RAW", "$t账号ID_RAW"}, msg.senderId);
        str({"$t骰子帐号", "$t骰子账号"}, address.id(msg.selfId, false)); str({"$t骰子昵称"}, resolveSelfName(msg));
        str({"$t平台"}, address.name()); str({"$t消息类型"}, group ? "group" : "private");
        if (group) {
            str({"$t群号"}, address.id(msg.targetId, true)); str({"$t群号_RAW"}, msg.targetId);
            const auto adapter = adapters_.getAdapter(msg.adapterId);
            str({"$t群名"}, adapter ? adapter->getGroupName(msg.targetId) : std::string());
        }
        const std::time_t now = std::time(nullptr);
        const std::tm local = utils::timezoneTm(now);
        number("$tYear", local.tm_year + 1900); number("$tMonth", local.tm_mon + 1); number("$tDay", local.tm_mday);
        number("$tDate", (local.tm_year + 1900) * 10000LL + (local.tm_mon + 1) * 100 + local.tm_mday);
        number("$tWeekday", local.tm_wday == 0 ? 7 : local.tm_wday);
        number("$tHour", local.tm_hour); number("$tMinute", local.tm_min); number("$tSecond", local.tm_sec);
        number("$tTimestamp", static_cast<long long>(now));
        number("$t人品", static_cast<long long>(std::hash<std::string>{}(msg.senderId + utils::formatTimeInTimezone(now, "%Y%m%d")) % 100) + 1);
        number("$t当前骰子面数", rollOptions(msg).defaultFaces);
        number("$t文本长度", static_cast<long long>(msg.content.size()));
        return vars;
    }

private:
    ScriptVarGet scriptVarGet_;
    ScriptVarSet scriptVarSet_;

    /// $m个人变量、$g群变量在插件存储里的键；其他名称返回空。
    static std::string scriptStoreKey(const Message& msg, const std::string& name) {
        if (name.rfind("$m", 0) == 0) return "u:" + msg.senderId + ":" + name.substr(2);
        if (name.rfind("$g", 0) == 0) return "g:" + (msg.type == MessageType::kPrivate ? std::string() : msg.targetId) + ":" + name.substr(2);
        return {};
    }
    /// 与 .draw 相同的次序：本群临时牌堆，其次文件牌堆。
    std::optional<std::string> drawForTemplate(const Message& msg, const std::string& name) {
        if (msg.type != MessageType::kPrivate)
            if (const json decks = getTempDecks(msg); decks.contains(name) && decks[name].is_array()) {
                std::vector<std::string> items;
                for (const auto& entry : decks[name]) if (entry.is_string()) items.push_back(entry.get<std::string>());
                if (!items.empty()) return pickChoice(items);
            }
        if (!deck_.has(name)) return std::nullopt;
        return deck_.drawFromDeck(name).value_or("");
    }

public:
