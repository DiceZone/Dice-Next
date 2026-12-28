// Included inside CommandRouter: .group 的成员管理与群词条。

static std::string groupMemberId(const json& member) {
    if (!member.is_object() || !member.contains("user_id")) return {};
    const auto& id = member["user_id"];
    return id.is_string() ? id.get<std::string>() : id.is_number_integer() ? id.dump() : std::string();
}

/// 被 @ 的成员；没有时读取 @p text 开头的账号，读到的账号从 @p text 移除。
static std::vector<std::string> takeGroupMembers(const Message& msg, std::string& text, bool several) {
    std::vector<std::string> members;
    for (const auto& id : msg.atList)
        if (id != "all" && id != msg.selfId && (several || members.empty())) members.push_back(id);
    while (several || members.empty()) {
        auto [word, rest] = splitCommand(text);
        if (word.size() < 5 || !isAllDigits(word)) break;
        members.push_back(word);
        text = rest;
    }
    return members;
}

static bool isGroupModeration(const std::string& word) {
    static const std::set<std::string> words = {"pause", "restart", "card", "title", "ban", "kick"};
    return words.count(word) != 0;
}

/// @p msg 已指向目标群；从别处管理时不带 @ 列表与群内身份。
std::string handleGroupModeration(Locale loc, const Message& msg, const std::string& word, std::string text) {
    const auto a = adapters_.getAdapter(msg.adapterId);
    if (!a) return i18n_.tr(loc, "group.unsupported");
    const auto& group = msg.targetId;

    const bool moderator = senderHasGroupModerationPrivilege(msg) || senderTrust(msg) >= kTrustAdmin;
    auto members = word == "pause" || word == "restart" ? std::vector<std::string>{} : takeGroupMembers(msg, text, word == "kick");
    const bool own = word == "card" && !members.empty() && members.front() == msg.senderId;
    if (!moderator && !own) return i18n_.tr(loc, "gate.no_perm");
    // 身份尚未取得时照常提交，由平台判断。
    const std::string self = a->getSelfRole(group);
    if (word == "title" ? self == "member" || self == "admin" : self == "member")
        return i18n_.tr(loc, word == "title" ? "group.bot_not_owner" : "group.bot_not_admin");

    if (word == "pause" || word == "restart") {
        if (!a->setGroupWholeBan(group, word == "pause")) return i18n_.tr(loc, "group.unsupported");
        return i18n_.tr(loc, word == "pause" ? "group.whole_ban" : "group.whole_unban");
    }
    const auto capabilities = a->capabilities();
    if ((word == "ban" || word == "kick") && !capabilities.value(word, false)) return i18n_.tr(loc, "group.unsupported");
    if (members.empty()) return i18n_.tr(loc, "group.member_missing");
    const auto label = [&](const std::string& user) { return dice::notice::identity(personNameOf(msg, user), user); };
    // 群主与管理员不能经由骰娘互相处置；还不知道对方身份时先取得成员列表，插件的调用照常提交。
    if ((word == "ban" || word == "kick") && std::any_of(members.begin(), members.end(),
            [&](const std::string& user) { return !a->knowsMemberRole(group, user); })) {
        a->refreshMembers(group);
        if (!actsAsBot(msg)) return i18n_.tr(loc, "group.members_loading");
    }
    const auto immune = [&](const std::string& user) {
        return a->isGroupOwner(group, user) || a->isGroupAdmin(group, user);
    };

    if (word == "kick") {
        std::string kicked, denied;
        for (const auto& user : members) {
            const bool refuse = immune(user);
            if (!refuse) a->setGroupKick(group, user);
            auto& list = refuse ? denied : kicked;
            list += (list.empty() ? "" : "、") + label(user);
        }
        std::string out;
        if (!kicked.empty()) out = i18n_.tr(loc, "group.kicked", {{"list", kicked}});
        if (!denied.empty()) out += (out.empty() ? "" : "\n") + i18n_.tr(loc, "group.member_immune", {{"list", denied}});
        return out;
    }
    const std::string& user = members.front();
    if (word == "ban") {
        if (immune(user)) return i18n_.tr(loc, "group.member_immune", {{"list", label(user)}});
        if (text.empty()) return i18n_.tr(loc, "group.ban_value");
        const auto minutes = rollFor(msg, text, 100);
        if (!minutes.ok() || minutes.modifiedTotal > 43200) return i18n_.tr(loc, "group.ban_value");
        const int total = (std::max)(0, static_cast<int>(minutes.modifiedTotal));
        a->setGroupBan(group, user, total * 60);
        if (!total) return i18n_.tr(loc, "group.unbanned", {{"user", label(user)}});
        const std::string value = std::to_string(total);
        return i18n_.tr(loc, "group.banned", {{"user", label(user)}, {"minutes", isAllDigits(text) ? value : text + "=" + value}});
    }
    if (word == "title") a->setGroupSpecialTitle(group, user, text);
    else a->setGroupCard(group, user, text);
    return i18n_.tr(loc, "group." + word + (text.empty() ? "_cleared" : "_set"), {{"user", label(user)}, {"text", text}});
}

/// 群词条：对应的群设置，以及修改所需的信任等级（0 = 群管理员即可）。
struct GroupTerm { std::string key; int trust; };
static const std::map<std::string, GroupTerm>& groupTerms() {
    static const std::map<std::string, GroupTerm> terms = {
        {"停用指令", {"externalMode", 0}}, {"外置", {"externalMode", 0}}, {"禁用回复", {"replyDisabled", 0}},
        {"许可使用", {"groupLicense", 1}}, {"免清", {"cleanupExempt", 2}}, {"协议无效", {"protocolInvalid", 3}},
        {"免黑", {"banExempt", 4}}, {"忽略", {"locked", 4}},
    };
    return terms;
}
