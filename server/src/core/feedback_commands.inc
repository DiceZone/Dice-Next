// Included inside CommandRouter. Simulated/virtual invocations never own a live identity.
static bool isFeedbackWord(const std::string& word) {
    return word == "feedback" || word == "fb";
}
static std::string feedbackLiteral(std::string text) {
    // Reports are plain text, never adapter segments, media or template instructions.
    std::string safe;
    for (char c : text) {
        if (c == '[')
            safe += "［";
        else if (c == '{')
            safe += "｛";
        else if (c == '<')
            safe += "＜";
        else if (c == '@')
            safe += "＠";
        else if (c != '\r' && c != '\0')
            safe += c;
        if (safe.size() >= 2600 && (static_cast<unsigned char>(c) < 128)) {
            safe += "…";
            break;
        }
    }
    return safe;
}
// 开发团队的修复通知按收件人的语言重写；其余消息原样（转成纯文字）显示。
std::string feedbackMessageText(const Locale& loc, const json& ticket, const json& message) {
    if (message.value("event", "") == "released" && !ticket.value("version", "").empty())
        return i18n_.tr(loc, "feedback.released", {{"version", ticket.value("version", "")}});
    return feedbackLiteral(message.value("text", ""));
}
std::optional<std::string> liveFeedback(const Message& msg, bool enabled) {
    const auto body = commandBody(msg.content);
    if (!body)
        return {};
    auto [word, args] = splitCommand(command_spacing::command(*body));
    if (!isFeedbackWord(toLower(word)))
        return {};
    if (!enabled || msg.fromSelf || isForAnotherBot(msg) ||
        (silentGlobal(msg) && !isMaster(msg) && senderTrust(msg) < 4) || (groupExternalMode(msg) && !isMaster(msg)))
        return std::string();
    const auto loc = resolver_.resolve(msg);
    if (auto blocked = gateCommand(loc, msg, "send"))
        return blocked;
    if (auto filtered = filterSensitiveCommand(loc, msg, msg.content))
        return filtered;
    auto adapter = adapters_.getAdapter(msg.adapterId);
    const bool pv = msg.type == MessageType::kPrivate;
    auto native = msg.platform == "qq_official" && msg.extra.is_object()
                      ? msg.extra.value("__identity_native_sender", std::string())
                      : std::string();
    feedback::Sender sender{msg.platform,
                            msg.adapterId,
                            msg.selfId,
                            msg.senderId,
                            resolveNickDisplay(msg),
                            pv ? "" : msg.targetId,
                            adapter ? adapter->version() : "",
                            isMaster(msg),
                            pv,
                            native};
    auto result = feedback_.command(sender, args);
    auto tr = [&](const std::string& key, const I18n::Args& args = I18n::Args{}) {
        return i18n_.tr(loc, "feedback." + key, args);
    };
    if (result.contains("help"))
        return tr("help");
    if (result.contains("error"))
        return tr(result.at("error").get<std::string>());
    if (result.contains("confirm"))
        return tr("confirm", {{"code", result.at("confirm").get<std::string>()}});
    auto label = [&](const json& item) {
        const auto sync = item.value("sync", "");
        if (sync == "rejected")
            return "#" + item.value("id", "") + " · " +
                   tr("rejected", {{"reason", tr(item.value("retryError", "unavailable"))}});
        auto key = sync == "failed" ? "failed" : sync == "queued" ? "queued" : item.value("status", "open");
        return "#" + item.value("id", "") + " · " + tr(key);
    };
    if (result.contains("items")) {
        std::string out;
        for (const auto& item : result["items"])
            out += (out.empty() ? "" : "\n") + label(item) + "  " + feedbackLiteral(item.value("title", ""));
        return out.empty() ? tr("empty") : out;
    }
    if (result.contains("messages")) {
        std::string out = label(result);
        const auto& items = result["messages"];
        for (size_t i = items.size() > 6 ? items.size() - 6 : 0; i < items.size(); ++i)
            out += "\n" + tr(items[i].value("role", "user")) + " · " + feedbackMessageText(loc, result, items[i]);
        return out;
    }
    return tr(result.value("sync", "") == "queued" ? "saved" : "done", {{"id", result.value("id", "")}});
}
void feedbackNotification(const json& d, bool owner) {
    auto adapter = adapters_.getAdapter(d.value("adapter", ""));
    if (!adapter || !adapter->isConnected() || adapter->platform() != d.value("platform", "") ||
        (!d.value("self", "").empty() && adapter->getLoginId() != d.value("self", "")))
        return;
    Message pm;
    pm.adapterId = adapter->id();
    pm.platform = adapter->platform();
    pm.type = MessageType::kPrivate;
    const auto id = d.value("id", "");
    const auto& last = d.at("messages").back();
    auto send = [&](const std::string& target) {
        pm.targetId = target;
        pm.senderId = target;
        auto loc = resolver_.resolve(pm);
        std::string info =
            owner ? feedbackLiteral(d.value("name", "")) + " (" + d.value("uid", "") + ") " + d.value("group", "")
                  : "";
        pm.content = i18n_.tr(loc, "feedback.notification",
                              {{"id", id},
                               {"origin", info},
                               {"body", d.value("status", "") == "closed" && last.value("event", "") != "released"
                                            ? i18n_.tr(loc, "feedback.closed")
                                            : feedbackMessageText(loc, d, last)}});
        pm.senderId = adapter->getLoginId();
        adapter->sendMessage(pm);
    };
    if (!owner) {
        send(d.value("uid", ""));
        return;
    }
    std::set<std::string> sent;
    for (const auto& master : masters()) {
        if ((!master.platform.empty() && master.platform != pm.platform) ||
            (!master.adapterId.empty() && master.adapterId != pm.adapterId))
            continue;
        if (sent.insert(master.id).second)
            send(master.id);
    }
}
