// Included inside CommandRouter: 原版 .admin 的配置项与状态，.reply、.helpdoc 在聊天里的编辑。

/// 原版 `.admin 配置项 [值]` 对应的设置。inverse：原版的 1 表示关闭。
struct AdminOption {
    const char* name;
    std::vector<std::string> paths;
    int maximum = 1;   // 1 = 开关，否则为 0～maximum 的数值
    bool inverse = false;
};
static const std::vector<AdminOption>& adminOptions() {
    static const std::vector<AdminOption> options = {
        {"DisabledGlobal", {"dice/silent_global"}}, {"DisabledListenAt", {"dice/listen_at_when_off"}, 1, true},
        {"DisabledMe", {"dice/disabled_me"}}, {"DisabledJrrp", {"dice/disabled_jrrp"}}, {"DisabledDeck", {"dice/disabled_deck"}},
        {"DisabledDraw", {"dice/disabled_draw"}}, {"DisabledSend", {"dice/disabled_send"}}, {"Private", {"dice/whitelist_only"}},
        {"ListenGroupRequest", {"dice/listen_group_request"}}, {"ListenGroupAdd", {"dice/listen_group_add"}},
        {"ListenFriendRequest", {"dice/listen_friend_request"}}, {"ListenFriendAdd", {"dice/listen_friend_add"}},
        {"LeaveBlackQQ", {"dice/leave_black_qq"}}, {"ListenGroupKick", {"dice/listen_group_kick", "dice/listen_other_dice_kick"}},
        {"ListenGroupBan", {"dice/listen_group_ban", "dice/leave_on_mute"}}, {"KickedBanInviter", {"dice/kicked_ban_inviter"}},
        {"BannedBanInviter", {"dice/banned_ban_inviter"}}, {"ReferMsgReply", {"dice/quote_reply"}},
        {"GroupInvalidSize", {"dice/max_group_size"}, 1000000}, {"GroupClearLimit", {"dice/group_clear_limit"}, 10000},
        {"InactiveUserLine", {"dice/user_record_days"}, 3650}, {"InactiveGroupLine", {"dice/group_record_days"}, 3650},
        {"DefaultCOCRoomRule", {"dice/default_coc_rule"}, 7},
    };
    return options;
}
std::string adminOptionValue(const AdminOption& option) const {
    const json value = cfg_.get<json>(option.paths.front(), json());
    if (option.maximum > 1) return std::to_string(value.is_number_integer() ? value.get<int>() : 0);
    return (value.is_boolean() && value.get<bool>()) != option.inverse ? "1" : "0";
}

/// `.admin` 里不涉及授权的部分，管理员（信任 4）即可使用；不认识的子指令返回空。
std::optional<std::string> handleAdminOption(Locale loc, const Message& msg, const std::string& word, const std::string& args) {
    const std::string w = toLower(word), value = trim(args);
    for (const auto& option : adminOptions()) {
        if (toLower(option.name) != w) continue;
        if (value.empty())
            return i18n_.tr(loc, "admin.option_show", {{"key", option.name}, {"value", adminOptionValue(option)}});
        if (!isAllDigits(value) || value.size() > 7 || parseIntOr(value, -1) > option.maximum)
            return i18n_.tr(loc, "admin.option_range", {{"key", option.name}, {"max", std::to_string(option.maximum)}});
        const int number = parseIntOr(value, 0);
        for (const auto& path : option.paths)
            cfg_.set<json>(path, option.maximum > 1 ? json(number) : json((number != 0) != option.inverse));
        if (!cfg_.save()) return i18n_.tr(loc, "notice.save_failed");
        notifyMasters({"settings_change", "骰娘设置变更", "已通过指令 .admin 将 " + std::string(option.name) + " 设置为 " + value + "。", 2}, msg.adapterId);
        return i18n_.tr(loc, "admin.option_set", {{"key", option.name}, {"value", value}});
    }
    if (w == "on" || w == "off") return handleAdminOption(loc, msg, "DisabledGlobal", w == "off" ? "1" : "0");
    if (w == "only" || w == "public") return handleAdminOption(loc, msg, "Private", w == "only" ? "1" : "0");
    if (w == "state") return adminState(loc, msg);
    if (w == "dicelist") return listEntries(loc, 0, 2, "admin.dice_list");
    if (w == "isban") {
        const auto id = value.empty() ? atTarget(msg) : value;
        if (id.empty() || !isAllDigits(id)) return i18n_.tr(loc, "admin.usage");
        std::string found;
        for (const int type : {0, 1})
            if (const auto reason = banReason(type, 0, id))
                found += (found.empty() ? "" : "\n") + i18n_.tr(loc, type ? "admin.banned_group" : "admin.banned_user",
                    {{"id", id}, {"reason", reason->empty() ? i18n_.tr(loc, "admin.no_reason") : *reason}});
        return found.empty() ? i18n_.tr(loc, "admin.not_banned", {{"id", id}}) : found;
    }
    if (w == "delete") {
        if (isMaster(msg)) return i18n_.tr(loc, "admin.usage");
        setTrust(msg.platform, msg.senderId, kTrustAdmin - 1);
        return i18n_.tr(loc, "admin.resigned");
    }
    if (w == "dismiss" && !value.empty()) return handleDismiss(loc, value, msg, false, true);
    return std::nullopt;
}

std::string adminState(Locale loc, const Message& msg) {
    std::string owners, disabled;
    for (const auto& owner : masters())
        if (owner.platform.empty() || owner.platform == msg.platform) owners += (owners.empty() ? "" : "、") + owner.id;
    for (const auto& command : globalDisabledCmds(msg)) disabled += (disabled.empty() ? "." : " .") + command;
    int users = 0, cards = 0, blackUsers = 0, blackGroups = 0;
    try {
        namespace orm = sqlite_orm;
        if (auto* st = db_.getStorage()) {
            users = static_cast<int>(st->count<PlayerProfileRow>());
            blackUsers = static_cast<int>(st->count<BanlistRow>(orm::where(orm::c(&BanlistRow::targetType) == 0 and orm::c(&BanlistRow::listType) == 0)));
            blackGroups = static_cast<int>(st->count<BanlistRow>(orm::where(orm::c(&BanlistRow::targetType) == 1 and orm::c(&BanlistRow::listType) == 0)));
        }
        if (auto* st = db_.getCardStorage()) cards = static_cast<int>(st->count<CharacterCardRow>());
    } catch (...) { DICE_LOG_EXCEPTION("reading administrator status"); }
    const auto a = adapters_.getAdapter(msg.adapterId);
    const int friends = a ? a->getFriendCount() : -1;
    const auto none = i18n_.tr(loc, "admin.none");
    return i18n_.tr(loc, "admin.state", {
        {"masters", owners.empty() ? none : owners},
        {"mode", i18n_.tr(loc, whitelistOnly() ? "admin.mode_private" : "admin.mode_public")},
        {"silent", i18n_.tr(loc, silentGlobal(msg) ? "admin.yes" : "admin.no")},
        {"disabled", disabled.empty() ? none : disabled},
        {"groups", std::to_string(a ? a->getGroupList().size() : 0)},
        {"friends", friends < 0 ? i18n_.tr(loc, "system.unknown") : std::to_string(friends)},
        {"users", std::to_string(users)}, {"cards", std::to_string(cards)},
        {"black_users", std::to_string(blackUsers)}, {"black_groups", std::to_string(blackGroups)},
    });
}

/// `.admin notice [±窗口] [±级别|级别]`：窗口为 me / this / qq 账号 / group 群号；全部省略时列出。
std::string handleAdminNotice(Locale loc, const Message& msg, std::string args) {
    if (args.empty()) {
        std::string list;
        const json config = cfg_.get<json>("dice/notice", json::object());
        if (config.is_object() && config.contains("windows") && config["windows"].is_array())
            for (const auto& window : config["windows"]) {
                if (!window.is_object()) continue;
                const auto id = window.value("chat_id", std::string());
                list += "\n" + std::string(window.value("is_group", true) ? "group " : "qq ") + id + " "
                    + dice::notice::levelNames(window.value("level_mask", static_cast<int>(dice::notice::kAll)));
            }
        return list.empty() ? i18n_.tr(loc, "admin.notice_none") : i18n_.tr(loc, "admin.notice_list", {{"list", list}});
    }
    const bool erase = args.front() == '-';
    if (erase || args.front() == '+') args = trim(args.substr(1));
    auto [kind, rest] = splitCommand(args);
    kind = toLower(kind);
    const bool here = kind == "this" && msg.type != MessageType::kPrivate;
    if (here) rest = "group " + msg.targetId + " " + rest;
    else if (kind == "me" || kind == "this") rest = "qq " + msg.senderId + " " + rest;
    else rest = args;
    std::istringstream in(rest);
    std::string id, change;
    in >> kind >> id >> change;
    const std::string window = kind + " " + id + " ";
    bool ok = false, removed = erase;
    if (erase) {
        ok = change.empty() && updateLegacyNoticeWindow(window + "-65535", msg.platform, msg.adapterId);
    } else if (isAllDigits(change)) {   // 不带符号：直接设为这个级别
        removed = parseIntOr(change, 0) == 0;
        ok = updateLegacyNoticeWindow(window + "-65535", msg.platform, msg.adapterId)
            && (removed || updateLegacyNoticeWindow(window + "+" + change, msg.platform, msg.adapterId));
    } else {
        removed = change.starts_with("-");
        ok = updateLegacyNoticeWindow(window + change, msg.platform, msg.adapterId);
    }
    if (!ok) return i18n_.tr(loc, "admin.notice_usage");
    if (removed) return i18n_.tr(loc, "notice.removed");
    return i18n_.tr(loc, "notice.set", {{"level", change.starts_with("+") ? change.substr(1) : change}});
}

/// 回复规则按编号，或按触发词查找。
std::optional<ReplyRule> findReplyRule(const std::string& key) const {
    const auto rules = replyManager_->listRules();
    if (isAllDigits(key))
        for (const auto& rule : *rules) if (std::to_string(rule.id) == key) return rule;
    const auto wanted = toLower(key);
    for (const auto& rule : *rules) {
        std::string all;
        for (const auto& condition : rule.conditions) {
            if (toLower(condition.content) == wanted) return rule;
            all += (all.empty() ? "" : "|") + condition.content;
        }
        if (toLower(all) == wanted || (rule.conditions.empty() && toLower(rule.matchContent) == wanted)) return rule;
    }
    return std::nullopt;
}
static std::string replyTriggers(const ReplyRule& rule) {
    std::string out;
    for (const auto& condition : rule.conditions) out += (out.empty() ? "" : "|") + condition.content;
    return out.empty() ? rule.matchContent : out;
}

/// 保存一条聊天里写的规则：触发词相同的旧规则由它取代。
std::string saveReplyRule(Locale loc, const Message& msg, const std::string& title, const json& source) {
    std::vector<std::string> reasons;
    ReplyRule rule = legacyv2::reply_import_safety::convert(title, source, reasons);
    if (!reasons.empty()) return i18n_.tr(loc, "reply.invalid", {{"reason", reasons.front()}});
    const auto old = findReplyRule(replyTriggers(rule));
    const bool saved = old ? replyManager_->updateRule(old->id, rule) : replyManager_->addRule(rule) >= 0;
    if (!saved) return i18n_.tr(loc, "legacy_str.failed");
    notifyMasters({"settings_change", "自定义回复变更", "已通过指令 .reply 设置触发词「" + replyTriggers(rule) + "」。", 1}, msg.adapterId);
    return i18n_.tr(loc, "reply.set", {{"key", replyTriggers(rule)}});
}

/// `.reply` 除 on/off 以外的部分：list、show、get、del、set 与「触发词 回复」。
std::string handleReplyEdit(Locale loc, const Message& msg, const std::string& args, bool regex) {
    if (!replyManager_) return i18n_.tr(loc, "reply.usage");
    const int trust = isMaster(msg) ? kTrustMaster : senderTrust(msg);
    auto [word, rest] = splitCommand(trim(args));
    const std::string action = regex ? std::string() : toLower(word);
    if (trust < (action == "get" ? 2 : kTrustAdmin)) return i18n_.tr(loc, "gate.not_admin");
    if (action == "list") {
        const auto rules = replyManager_->listRules();
        const size_t pages = (std::max<size_t>)(1, (rules->size() + 19) / 20);
        const size_t page = (std::clamp<size_t>)(isAllDigits(rest) ? parseIntOr(rest, 1) : 1, 1, pages);
        std::string list;
        for (size_t i = (page - 1) * 20; i < rules->size() && i < page * 20; ++i) {
            const auto& rule = (*rules)[i];
            list += "\n" + std::to_string(rule.id) + ". " + replyTriggers(rule) + (rule.enabled ? "" : " ×");
        }
        return i18n_.tr(loc, "reply.list", {{"count", std::to_string(rules->size())}, {"page", std::to_string(page)},
            {"pages", std::to_string(pages)}, {"list", list}});
    }
    if (action == "show" || action == "get" || action == "del") {
        if (rest.empty()) return i18n_.tr(loc, "reply.usage");
        const auto rule = findReplyRule(rest);
        if (!rule) return i18n_.tr(loc, "reply.not_found", {{"key", rest}});
        const auto key = replyTriggers(*rule);
        if (action == "del") {
            if (!replyManager_->deleteRule(rule->id)) return i18n_.tr(loc, "legacy_str.failed");
            notifyMasters({"settings_change", "自定义回复变更", "已通过指令 .reply 删除触发词「" + key + "」。", 1}, msg.adapterId);
            return i18n_.tr(loc, "reply.deleted", {{"key", key}});
        }
        std::string results;
        for (const auto& result : rule->results) results += (results.empty() ? "" : "\n| ") + result;
        if (results.empty()) results = rule->replyContent;
        // 原样显示规则里写的内容，不展开其中的变量。
        const char* mode = rule->matchType == MatchType::kPrefix ? "reply.mode_prefix" : rule->matchType == MatchType::kSearch
            ? "reply.mode_search" : rule->matchType == MatchType::kRegex ? "reply.mode_regex" : "reply.mode_keyword";
        return applySelf(msg, i18n_.tr(loc, "reply.show", {{"id", std::to_string(rule->id)}, {"key", key}, {"mode", i18n_.tr(loc, mode)}}))
            + "\n" + feedbackLiteral(results);
    }
    if (action == "set") {   // Match=你好|您好 Limit=cd:30 Text=在的
        json source = json::object();
        std::string title;
        while (!rest.empty()) {
            const size_t equals = rest.find('=');
            if (equals == std::string::npos) return i18n_.tr(loc, "reply.usage");
            const std::string attribute = toLower(trim(rest.substr(0, equals)));
            rest = rest.substr(equals + 1);
            if (attribute == "text" || attribute == "deck") {
                source["echo"] = attribute == "text" ? "Text" : "Deck";
                if (attribute == "text") source["answer"] = trim(rest);
                else source["answer"] = replyChoices(rest);
                break;
            }
            // 值到下一个「属性=」为止。
            static const std::regex next(R"([\s]+(?=(?:title|type|limit|match|prefix|search|regex|text|deck)=))", std::regex::icase);
            std::smatch found;
            std::string field = rest;
            if (std::regex_search(rest, found, next)) {
                field = rest.substr(0, found.position());
                rest = rest.substr(found.position() + found.length());
            } else rest.clear();
            field = trim(field);
            if (attribute == "match" || attribute == "prefix" || attribute == "search") source[attribute] = replyChoices(field);
            else if (attribute == "regex") source[attribute] = json::array({field});
            else if (attribute == "limit" || attribute == "type") source[attribute] = field;
            else if (attribute != "title") return i18n_.tr(loc, "reply.usage");
            if (title.empty() && attribute != "limit" && attribute != "type") title = field;
        }
        return title.empty() ? i18n_.tr(loc, "reply.usage") : saveReplyRule(loc, msg, title, source);
    }
    // `.reply 触发词 回复1|回复2`；触发词后面也可以用等号。`.replyre` 的触发词是正则表达式。
    const size_t split = args.find_first_of(regex ? " \n" : " =\n");
    if (split == std::string::npos || split == 0) return i18n_.tr(loc, "reply.usage");
    const std::string trigger = trim(args.substr(0, split));
    const json answers = replyChoices(args.substr(split + 1));
    if (answers.empty()) return i18n_.tr(loc, "reply.usage");
    return saveReplyRule(loc, msg, trigger, {{regex ? "regex" : "match", regex ? json::array({trigger}) : replyChoices(trigger)},
        {"echo", "Deck"}, {"answer", answers}});
}
static json replyChoices(const std::string& text) {
    json items = json::array();
    std::stringstream parts(text);
    for (std::string item; std::getline(parts, item, '|');)
        if (!trim(item).empty()) items.push_back(trim(item));
    return items;
}

/// 写入或移除一条文案覆盖；@p value 为空指针时恢复默认。
bool saveTextOverride(Locale loc, const std::string& key, const std::string* value) {
    auto* st = db_.getStorage();
    if (!st) return false;
    const std::string locale = localeToString(loc);
    try {
        namespace orm = sqlite_orm;
        st->remove_all<I18nOverrideRow>(orm::where(orm::c(&I18nOverrideRow::locale) == locale and orm::c(&I18nOverrideRow::key) == key));
        if (!value) { i18n_.clearOverride(loc, key); return true; }
        I18nOverrideRow row; row.locale = locale; row.key = key; row.value = *value; row.format = "plain";
        st->insert(row);
        i18n_.setOverride(loc, key, *value, ContentFormat::kPlainText);
        return true;
    } catch (...) { DICE_LOG_EXCEPTION("saving a text override"); return false; }
}

/// `.helpdoc 词条 内容` / `.helpdoc 词条 reset`：自定义帮助词条。不是编辑时返回空。
std::optional<std::string> editHelpEntry(Locale loc, const Message& msg, const std::string& args) {
    const size_t split = args.find_first_of(" \n");
    if (split == std::string::npos || (!isMaster(msg) && senderTrust(msg) < kTrustAdmin)) return std::nullopt;
    const std::string topic = trim(args.substr(0, split)), content = trim(args.substr(split + 1));
    // 带空格的现有词条仍按查询处理。
    if (topic.empty() || content.empty() || selectHelpExact(toLower(args), msg, loc)) return std::nullopt;
    const bool reset = toLower(content) == "reset";
    if (!saveTextOverride(loc, "help.topic." + topic, reset ? nullptr : &content)) return i18n_.tr(loc, "legacy_str.failed");
    return i18n_.tr(loc, reset ? "helpdoc.entry_reset" : "helpdoc.entry_set", {{"topic", topic}});
}

/// 没有同名词条时的后备：原版的词条名称，以及指令自己的用法说明。
std::optional<std::string> fallbackHelp(Locale loc, const Message& msg, std::string topic) const {
    static const std::map<std::string, std::string> names = {
        {"掷骰", "r"}, {"rd", "r"}, {"暗骰", "rh"}, {"检定", "ra"}, {"rc", "ra"}, {"奖惩骰", "rb"}, {"奖励骰", "rb"}, {"惩罚骰", "rb"},
        {"rp", "rb"}, {"理智检定", "sc"}, {"疯狂症状", "ti"}, {"li", "ti"}, {"成长检定", "en"}, {"房规", "setcoc"}, {"骰池", "ww"},
        {"属性记录", "st"}, {"人物卡", "pc"}, {"角色卡", "pc"}, {"昵称", "nn"}, {"默认骰", "set"}, {"旁观", "ob"}, {"旁观模式", "ob"},
        {"先攻", "ri"}, {"init", "ri"}, {"牌堆", "deck"}, {"draw", "deck"}, {"日志", "log"}, {"今日人品", "jrrp"}, {"随机姓名", "name"},
        {"nnn", "name"}, {"规则", "rules"}, {"规则速查", "rules"}, {"rule", "rules"}, {"开关", "bot"}, {"群管", "group"}, {"群管理", "group"},
        {"入群欢迎", "welcome"}, {"欢迎词", "welcome"}, {"退群", "dismiss"}, {"退群指令", "dismiss"}, {"授权许可", "group_license"},
        {"authorize", "group_license"}, {"自定义回复", "reply"}, {"管理员", "admin"}, {"用户", "legacy_user"}, {"user", "legacy_user"},
        {"模块", "mod"}, {"系统", "system"},
    };
    if (const auto it = names.find(topic); it != names.end()) topic = it->second;
    if (auto entry = selectHelpExact(topic, msg, loc)) return renderSelectedHelp(*entry, msg, loc);
    if (topic.empty() || topic.find_first_not_of("abcdefghijklmnopqrstuvwxyz_") != std::string::npos) return std::nullopt;
    const std::string key = topic + ".usage";
    const auto usage = i18n_.tr(loc, key);
    return usage == key ? std::nullopt : std::optional(usage);
}
