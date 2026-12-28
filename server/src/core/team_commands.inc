// Included inside CommandRouter: .team 小队。每个群可以有多支小队，其中一支是当前小队。

static constexpr size_t kTeamMembers = 50, kTeams = 20;

json loadTeams(const Message& msg) const {
    try { auto saved = json::parse(getGroupSetting(msg, "teams")); if (saved.is_object() && saved.contains("list") && saved["list"].is_object()) return saved; } catch (...) {}
    return json{{"active", ""}, {"list", json::object()}};
}
void saveTeams(const Message& msg, const json& teams) { setGroupSetting(msg, "teams", teams["list"].empty() ? "" : teams.dump()); }

/// 消息里 @ 到的人，不含骰娘与全体成员。
std::vector<std::string> mentionedPlayers(const Message& msg) const {
    std::vector<std::string> out;
    for (const auto& id : msg.atList)
        if (id != "all" && id != msg.selfId && !isDiceBot(id) && std::find(out.begin(), out.end(), id) == out.end()) out.push_back(id);
    return out;
}

/// 单个玩家的掷骰与检定指令；@p player 是掷骰的人，@p actor 是发出指令的人。
std::optional<std::string> playerRoll(Locale loc, const Message& msg, const Message& player, const std::string& cmd, const Message& actor) {
    if (auto r = tryHandleHiddenPool(loc, player, cmd, actor)) return r;
    if (auto r = tryHandleRdc(loc, player, cmd)) return r;
    if (auto r = tryHandleRdx(loc, player, cmd)) return r;
    if (auto r = tryHandleRoll(loc, player, cmd, actor)) return r;
    if (auto r = tryHandleRx(loc, msg, cmd, player, actor)) return r;
    if (auto r = tryHandleBrpCheck(loc, player, cmd)) return r;
    if (auto r = tryHandleCheck(loc, player, cmd, actor)) return r;
    if (auto r = tryHandleBP(loc, player, cmd)) return r;
    if (auto r = tryHandleSC(loc, player, cmd)) return r;
    if (auto r = tryHandleWW(loc, player, cmd)) return r;
    if (auto r = tryHandleDX(loc, player, cmd)) return r;
    return tryHandleEn(loc, player, cmd);
}

std::string handleTeam(Locale loc, const std::string& args, const Message& msg, ReplyContext& context) {
    if (msg.type != MessageType::kGroup) return i18n_.tr(loc, "team.group_only");
    auto teams = loadTeams(msg);
    auto& list = teams["list"];
    const std::string active = list.contains(teams.value("active", "")) ? teams["active"].get<std::string>() : list.size() == 1 ? list.begin().key() : "";
    const auto [verbRaw, rest] = splitCommand(trim(args));
    std::string verb = toLower(verbRaw);
    if (verb == "help" || (verb.empty() && active.empty())) return i18n_.tr(loc, "help.topic.team");

    const auto named = [&](const std::string& name) { return name.empty() ? active : name; };
    const auto missing = [&](const std::string& name) {
        return name.empty() ? i18n_.tr(loc, "team.none") : i18n_.tr(loc, "team.not_found", {{"team", name}});
    };
    const auto mayManage = [&](const json& team) {
        return team.value("by", "") == msg.senderId || gameIsGm(msg, msg.senderId) || senderIsGroupAdmin(msg) || isMaster(msg);
    };
    const auto members = [](const json& team) { return team.value("members", std::vector<std::string>{}); };
    const auto show = [&](const std::string& name) {
        std::string lines;
        int number = 0;
        for (const auto& id : members(list[name])) lines += "\n" + std::to_string(++number) + ". " + displayName(playerView(msg, id));
        return i18n_.tr(loc, "team.show", {{"team", name}, {"count", std::to_string(number)}, {"list", lines}});
    };

    if (verb.empty() || verb == "show") {
        const auto name = named(rest);
        return list.contains(name) ? show(name) : missing(name);
    }
    if (verb == "list") {
        if (list.empty()) return i18n_.tr(loc, "team.none");
        std::string lines;
        for (const auto& [name, team] : list.items())
            lines += "\n" + std::string(name == active ? "★" : "　") + name + " (" + std::to_string(members(team).size()) + ")";
        return i18n_.tr(loc, "team.list", {{"count", std::to_string(list.size())}, {"list", lines}});
    }
    if (verb == "new" || verb == "create" || verb == "add" || verb == "me" || verb == "join") {
        std::string name = rest;
        auto joining = mentionedPlayers(msg);
        if (verb == "me" || verb == "join") joining = {msg.senderId};
        else if (toLower(name) == "me") { joining.push_back(msg.senderId); name.clear(); }
        if (name.empty()) name = active.empty() || verb == "new" || verb == "create" ? i18n_.tr(loc, "team.default_name") : active;
        if (name.size() > 60) return i18n_.tr(loc, "team.name_long");
        if (!list.contains(name)) {
            if (list.size() >= kTeams) return i18n_.tr(loc, "team.too_many", {{"max", std::to_string(kTeams)}});
            list[name] = {{"by", msg.senderId}, {"members", json::array()}};
            teams["active"] = name;
        }
        auto current = members(list[name]);
        for (const auto& id : joining)
            if (std::find(current.begin(), current.end(), id) == current.end()) current.push_back(id);
        if (current.size() > kTeamMembers) return i18n_.tr(loc, "team.full", {{"max", std::to_string(kTeamMembers)}});
        list[name]["members"] = current;
        saveTeams(msg, teams);
        return show(name);
    }
    if (verb == "set") {
        if (rest.empty() || !list.contains(rest)) return missing(rest);
        teams["active"] = rest;
        saveTeams(msg, teams);
        return i18n_.tr(loc, "team.active", {{"team", rest}});
    }
    if (verb == "rm" || verb == "leave") {
        auto leaving = mentionedPlayers(msg);
        std::string name = rest;
        if (verb == "leave" || toLower(name) == "me") { leaving = {msg.senderId}; if (verb != "leave") name.clear(); }
        if (leaving.empty()) return i18n_.tr(loc, "team.rm_usage");
        name = named(name);
        if (!list.contains(name)) return missing(name);
        if ((leaving.size() != 1 || leaving.front() != msg.senderId) && !mayManage(list[name])) return i18n_.tr(loc, "team.no_perm");
        auto current = members(list[name]);
        std::erase_if(current, [&](const auto& id) { return std::find(leaving.begin(), leaving.end(), id) != leaving.end(); });
        list[name]["members"] = current;
        saveTeams(msg, teams);
        return show(name);
    }
    if (verb == "del" || verb == "clear" || verb == "clr" || verb == "rename") {
        std::string name = rest, renamed;
        if (verb == "rename") {
            const auto [first, second] = splitCommand(rest);
            renamed = second.empty() ? first : second;
            name = second.empty() ? active : first;
            if (renamed.empty() || renamed.size() > 60) return i18n_.tr(loc, renamed.empty() ? "team.rename_usage" : "team.name_long");
        } else name = named(name);
        if (!list.contains(name)) return missing(name);
        if (!mayManage(list[name])) return i18n_.tr(loc, "team.no_perm");
        if (verb == "rename") {
            if (list.contains(renamed)) return i18n_.tr(loc, "team.exists", {{"team", renamed}});
            list[renamed] = list[name];
            if (name == active) teams["active"] = renamed;
        }
        if (verb == "del" || verb == "rename") list.erase(name);
        else list[name]["members"] = json::array();
        saveTeams(msg, teams);
        return i18n_.tr(loc, verb == "rename" ? "team.renamed" : verb == "del" ? "team.deleted" : "team.cleared", {{"team", name}, {"new", renamed}});
    }

    // 以下都以当前小队为对象。
    if (!list.contains(active)) return missing(active);
    const auto team = members(list[active]);
    if (team.empty()) return i18n_.tr(loc, "team.empty", {{"team", active}});
    if (verb == "call" || verb == "at") {
        std::string mentions;
        for (const auto& id : team) mentions += (mentions.empty() ? "" : " ") + ("[CQ:at,qq=" + id + "]");
        return i18n_.tr(loc, "team.call", {{"team", active}, {"list", mentions}, {"text", rest}});
    }
    if (verb == "draw") {
        auto pool = team;
        const int count = (std::clamp)(parseIntOr(rest, 1), 1, static_cast<int>(pool.size()));
        std::string drawn;
        for (int i = 0; i < count; ++i) {
            const auto picked = pickChoice(pool);
            drawn += (i ? "、" : "") + displayName(playerView(msg, picked));
            pool.erase(std::find(pool.begin(), pool.end(), picked));
        }
        return i18n_.tr(loc, "team.draw", {{"team", active}, {"count", std::to_string(count)}, {"list", drawn}});
    }
    // 掷骰、检定、录卡：全队依次执行同一条指令。
    static const std::set<std::string> rolls = {"r", "rd", "rh", "rx", "ra", "rah", "rc", "rch", "rb", "rp", "sc", "en", "ww", "w", "dx", "st"};
    const auto word = verb.substr(0, verb.find_first_not_of("abcdefghijklmnopqrstuvwxyz"));   // .team ra侦查
    if (rolls.count(word) && !(word == verb && rest.empty() && word != "r" && word != "rd" && word != "rh")) {
        if (word == "st" && !(gameIsGm(msg, msg.senderId) || senderIsGroupAdmin(msg) || isMaster(msg))) return i18n_.tr(loc, "team.no_perm");
        if (word == "st" && std::set<std::string>{"show", "del", "rm", "clr", "export", "json"}.count(toLower(splitCommand(rest).first))) return i18n_.tr(loc, "help.topic.team");
        std::string out;
        for (const auto& id : team) {
            const auto player = playerView(msg, id);
            context.select(player);
            const auto reply = word == "st" ? tryHandleST(loc, player, trim(args)) : playerRoll(loc, msg, player, trim(args), context.actor);
            if (reply && !reply->empty()) out += (out.empty() ? "" : "\n") + *reply;
        }
        context.select(msg);
        s_replyCat = "roll";
        return out.empty() ? out : i18n_.tr(loc, "team.result", {{"team", active}, {"list", "\n" + out}});
    }
    // `.team sort 敏捷`、`.team 敏捷`：按属性从高到低排列。
    const std::string attr = profileAttribute(msg, verb == "sort" ? rest : trim(args));
    if (attr.empty()) return i18n_.tr(loc, "help.topic.team");
    std::vector<std::pair<int, std::string>> values;
    std::string unknown;
    for (const auto& id : team) {
        const auto player = playerView(msg, id);
        const auto value = cards_.getAttr(id, cardScope(player), CharacterCardStore::canonical(attr));
        const auto usable = value ? value : checkAttribute(player, attr);
        if (usable) values.emplace_back(*usable, displayName(player));
        else unknown += (unknown.empty() ? "" : "、") + displayName(player);
    }
    if (values.empty()) return i18n_.tr(loc, "team.no_attr", {{"team", active}, {"attr", attr}});
    std::stable_sort(values.begin(), values.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::string lines;
    for (size_t i = 0; i < values.size(); ++i) lines += "\n" + std::to_string(i + 1) + ". " + values[i].second + " " + std::to_string(values[i].first);
    if (!unknown.empty()) lines += "\n" + i18n_.tr(loc, "team.unset", {{"list", unknown}});
    return i18n_.tr(loc, "team.sorted", {{"team", active}, {"attr", attr}, {"list", lines}});
}
