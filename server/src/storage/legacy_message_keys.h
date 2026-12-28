#pragma once

// Shared compatibility map for original Dice!V2 GlobalMsg keys (strXXX).
// Migration and live command compatibility must use the same audited map.

#include <algorithm>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>
#include "../common/sample_template.h"

namespace dice::legacyv2 {

inline const std::map<std::string, std::string>& msgKeyMap() {
    static const std::map<std::string, std::string> M = {
        {"strAddFriend", "event.friend_welcome"}, {"strAddGroup", "event.group_joined"},
        {"strBotOn", "bot.on"}, {"strBotOff", "bot.off"},
        {"strBotOnAlready", "bot.already_on"}, {"strBotOffAlready", "bot.already_off"},
        {"strHlpMsg", "help.main"}, {"strHlpNotFound", "help.unknown"},
        {"strJrrp", "fun.jrrp"},
        {"strRollCriticalSuccess", "dice.compat.check.single.critical"},
        {"strRollExtremeSuccess", "dice.compat.check.single.extreme"},
        {"strRollHardSuccess", "dice.compat.check.single.hard"},
        {"strRollRegularSuccess", "dice.compat.check.single.regular"},
        {"strRollFailure", "dice.compat.check.single.failure"},
        {"strRollFumble", "dice.compat.check.single.fumble"},
        {"strRollSkill", "dice.compat.check.prefix"}, {"strRollSkillReason", "dice.compat.check.prefix_reason"},
        {"strRollSkillHidden", "dice.check.hidden"},
        {"strSanityRoll", "dice.compat.sanity.result"},
        {"strEnRoll", "dice.compat.growth.base"},
        {"strEnRollNotChange", "dice.compat.growth.unchanged"},
        {"strEnRollFailure", "dice.compat.growth.failure"},
        {"strEnRollSuccess", "dice.compat.growth.success"},
        {"strEnDefaultName", "card.en.default_name"},
        {"strCriticalSuccess", "dice.level.critical"}, {"strExtremeSuccess", "dice.level.extreme"},
        {"strHardSuccess", "dice.level.hard"}, {"strSuccess", "dice.level.regular"},
        {"strFailure", "dice.level.failure"}, {"strFumble", "dice.level.fumble"},
        {"strRollDice", "dice.roll.result"}, {"strRollDiceReason", "dice.roll.result_reason"},
        {"strDeckEmpty", "deck.empty"}, {"strDeckNotFound", "deck.no_deck"},
        {"strDeckNameEmpty", "deck.usage"}, {"strDeckProSet", "deck.default_set"},
        {"strSanInvalid", "card.sc.invalid_san"},
        {"strNameTooLongErr", "fun.nn.too_long"}, {"strNameNumTooBig", "fun.name.too_many"},
        {"strNameNumCannotBeZero", "fun.name.too_many"},
        {"strSetTooBig", "fun.set.invalid"}, {"strSetCannotBeZero", "fun.set.invalid"},
        {"strWelcomeMsgUpdateNotice", "welcome.set"}, {"strWelcomeMsgClearNotice", "welcome.off"},
        {"strWelcomeMsgClearErr", "welcome.none"}, {"strDismiss", "dismiss.leaving"},
        {"strLogNew", "log.new"}, {"strLogOn", "log.on"}, {"strLogOff", "log.off"},
        {"strGlobalOff", "gate.global_silent"},
        {"strDisabledJrrpGlobal", "gate.jrrp_global"}, {"strDisabledMeGlobal", "gate.me_global"},
        {"strDismissPrivate", "dismiss.private"}, {"strWelcomePrivate", "welcome.private"},
        {"strBlackGroup", "event.blacklist_group"}, {"strSummonEmpty", "fun.summon_empty"},
        {"strLeaveUnused", "event.leave_unused"}, {"strMEDisabledErr", "me.disabled"},
        {"strNotMaster", "gate.not_master"}, {"strNotAdmin", "gate.not_admin"},
        {"strPermissionDeniedErr", "gate.perm_denied"}, {"strSelfPermissionErr", "gate.self_perm"},
        {"strRuleNotFound", "rule.not_found"}, {"strPropNotFound", "card.attr_missing"},
        {"strGameNew", "game.new"}, {"strGameAreaOpen", "game.area_open"},
        {"strGameAreaClosed", "game.area_closed"}, {"strGameMasterDenied", "game.master_denied"},
        {"strGameMastered", "game.mastered"}, {"strGameMasterList", "game.master_list"},
        {"strGameNotExist", "game.not_exist"}, {"strGameVoidHere", "game.void_here"},
        {"strGameNotMaster", "game.not_master"}, {"strGameItemSet", "game.item_set"},
        {"strGameItemShow", "game.item_show"}, {"strGameItemEmpty", "game.item_empty"},
        {"strGameJoined", "game.joined"}, {"strGamePlayerAlready", "game.player_already"},
        {"strGameExited", "game.exited"}, {"strGameNotJoined", "game.not_joined"},
        {"strGamePlayerEmpty", "game.player_empty"}, {"strGameKicked", "game.kicked"},
        {"strGameKickNotPlayer", "game.kick_not_player"}, {"strGameOver", "game.over"},
        {"strGameRouletteSet", "game.roulette_set"}, {"strGameRouletteHistory", "game.roulette_hist"},
        {"strGameRouletteEmpty", "game.roulette_empty"}, {"strGameRouletteReset", "game.roulette_reset"},
        {"strGameRouletteClear", "game.roulette_clear"}, {"strGameRouletteTooBig", "game.roulette_too_big"},
        {"strObEnter", "ob.joined"}, {"strObEnterAlready", "ob.already"},
        {"strObExit", "ob.exit"}, {"strObExitAlready", "ob.not_in"},
        {"strObListEmpty", "ob.empty"}, {"strObListClr", "ob.cleared"},
        {"strObOn", "ob.on"}, {"strObOff", "ob.off"},
        {"strObOnAlready", "ob.on_already"}, {"strObOffAlready", "ob.off_already"},
        // 以下各项的变量名与新版不同，由 legacyVariableNames() 逐键换名。
        // 自定义名单、.ak、团队与人物卡
        {"strObList", "ob.list"}, {"strLogEnd", "log.ended"},
        {"strLogOnAlready", "log.already_on"}, {"strLogNullErr", "log.not_recording"},
        {"strLogUpSuccess", "log.uploaded"}, {"strLogUpFailureEnd", "log.upload_failed"},
        {"strAkForkNew", "ak.created"}, {"strAkAdd", "ak.added"}, {"strAkAddEmpty", "ak.add_empty"},
        {"strAkDel", "ak.deleted"}, {"strAkOptEmptyErr", "ak.opt_empty"}, {"strAkNumErr", "ak.num_err"},
        {"strAkGet", "ak.got"}, {"strAkShow", "ak.show"}, {"strAkClr", "ak.cleared"},
        {"strPcNewEmptyCard", "pc.new"}, {"strPcCardSet", "pc.bound"}, {"strPcCardReset", "pc.unbound"},
        {"strPcCardRename", "pc.renamed"}, {"strPcCardDel", "pc.deleted"}, {"strPcCardCpy", "pc.copied"},
        {"strPcClr", "pc.cards_cleared"}, {"strPcCardList", "pc.list"}, {"strPcCardBuild", "pc.build_done"},
        {"strPcCardShow", "pc.show"}, {"strPcCardRedo", "pc.redo_done"}, {"strPcGroupList", "pc.groups"},
        {"strPcNameNotExist", "pc.not_found"}, {"strPcNameExist", "pc.new_exists"},
        {"strPcLockedWrite", "card.locked_w"}, {"strPcLockedRead", "card.locked_r"},
        {"strStModify", "card.st.done"}, {"strPropCleared", "card.cleared"}, {"strPropDeleted", "card.attr_deleted"},
        {"strProp", "card.show_one"}, {"strPropList", "card.show"}, {"strSanEmpty", "card.sc.no_san"},
        {"strUnknownPropErr", "dice.check.no_card"},
        {"strTempInsane", "card.insane.temp"}, {"strLongInsane", "card.insane.long"},
        {"strCOCBuild", "dice.coc.build"}, {"strDNDBuild", "dice.dnd.build"},
        // 掷骰、称呼与默认骰
        {"strRollHidden", "dice.roll.hidden"}, {"strRollMultiDice", "dice.roll.multi"},
        {"strRollMultiDiceReason", "dice.roll.multi_reason"},
        {"strRollTimeExceeded", "dice.roll.too_many"}, {"strRollTimeErr", "dice.roll.too_few"},
        {"strRollInit", "init.rolled"}, {"strSetDefaultDice", "fun.set.done"},
        {"strZeroDiceErr", "dice.error.why.count"}, {"strZeroTypeErr", "dice.error.why.faces"},
        {"strDiceTooBigErr", "dice.error.why.limit"}, {"strValueErr", "dice.error.why.syntax"},
        {"strNameGenerator", "fun.name.result"}, {"strNameSet", "fun.nn.set"},
        {"strNameDel", "fun.nn.clear"}, {"strNameClr", "fun.nn.clear_all"},
        // 牌堆
        {"strDrawCard", "deck.result"}, {"strDrawHidden", "deck.hidden"}, {"strDeckNew", "deck.session_created"},
        {"strDeckRestEmpty", "deck.session_exhausted"}, {"strDeckRestReset", "deck.session_reset"},
        {"strDeckDelete", "deck.session_deleted"}, {"strDeckListClr", "deck.session_cleared"},
        {"strDeckListEmpty", "deck.session_none"}, {"strDeckListFull", "deck.session_full"},
        // 群管、链接、帮助与模组
        {"strGroupAuthorized", "group_license.granted"}, {"strGroupLicenseApply", "group_license.pending"},
        {"strGroupSetOn", "group.term_set"}, {"strGroupSetOff", "group.term_cleared"},
        {"strGroupSetDenied", "group.term_denied"}, {"strGroupSetNotExist", "group.term_unknown"},
        {"strGroupWholeBan", "group.whole_ban"}, {"strGroupWholeUnban", "group.whole_unban"},
        {"strGroupBan", "group.banned"}, {"strGroupUnban", "group.unbanned"}, {"strGroupNotFound", "group.not_found"},
        {"strGroupCardSet", "group.card_set"}, {"strGroupTitleSet", "group.title_set"},
        {"strUserTrustShow", "trust.query"}, {"strUserTrusted", "trust.set"},
        {"strUserTrustDenied", "trust.target_higher"}, {"strUserTrustIllegal", "trust.range"},
        {"strLinked", "link.built"}, {"strLinkClose", "link.closed"},
        {"strLinkState", "link.state"}, {"strLinkList", "link.list"},
        {"strDefaultCOCShow", "setcoc.show"}, {"strDefaultCOCClr", "setcoc.cleared"}, {"strDefaultCOCNotFound", "setcoc.invalid"},
        {"strHlpSet", "helpdoc.entry_set"}, {"strHlpReset", "helpdoc.entry_reset"},
        {"strHelpNotFound", "help.unknown"}, {"strHelpSuggestion", "help.suggestions"}, {"strHelpRedirect", "help.redirect"},
        {"strModList", "mod.list"}, {"strModOn", "mod.enabled"}, {"strModOff", "mod.disabled"},
        {"strModOnAlready", "mod.already_on"}, {"strModOffAlready", "mod.already_off"},
        {"strModReload", "mod.reloaded"}, {"strModDelete", "mod.deleted"},
        {"strModNameEmpty", "mod.name_empty"}, {"strModNotFound", "mod.not_found"},
        {"strReplyOn", "reply.on"}, {"strReplyOff", "reply.off"}, {"strReplySet", "reply.set"},
        {"strReplyDel", "reply.deleted"}, {"strReplyKeyNotFound", "reply.not_found"}, {"strReplyList", "reply.list"},
        {"strCensorCaution", "censor.caution"}, {"strCensorWarning", "censor.warning"}, {"strCensorDanger", "censor.danger"},
        {"strMeOn", "me.on"}, {"strMeOff", "me.off"}, {"strMeOnAlready", "me.on_already"}, {"strMeOffAlready", "me.off_already"},
        {"strActionEmpty", "me.empty"}, {"strSendMsg", "send.master_done"}, {"strSendMasterMsg", "send.done"}, {"strSendMsgEmpty", "send.empty"},
    };
    return M;
}

/// 原版变量名 → 新版同一位置的变量名；空串表示新版把这部分并进了别的变量。
inline const std::vector<std::pair<std::string, std::string>>& legacyVariableNames(const std::string& key) {
    using Names = std::vector<std::pair<std::string, std::string>>;
    static const std::map<std::string, Names> M = {
        {"strLogEnd", {{"log_file", "log_name"}}}, {"strLogUpSuccess", {{"log_url", "url"}}},
        {"strLogUpFailureEnd", {{"ret", "error"}}},
        {"strAkForkNew", {{"fork", "title"}}}, {"strAkAdd", {{"fork", "title"}, {"li", "\n{list}"}}},
        {"strAkDel", {{"fork", "title"}, {"li", "\n{list}"}}}, {"strAkGet", {{"fork", "title"}, {"li", "\n{list}"}}},
        {"strAkShow", {{"fork", "title"}, {"li", "\n{list}"}}}, {"strAkClr", {{"fork", "title"}}},
        {"strPcNewEmptyCard", {{"char", "name"}, {"type", ""}}}, {"strPcCardSet", {{"char", "name"}}},
        {"strPcCardRename", {{"old_name", "old"}, {"new_name", "new"}}}, {"strPcCardDel", {{"char", "name"}}},
        {"strPcCardCpy", {{"char1", "destination"}, {"char2", "source"}}}, {"strPcCardList", {{"show", "\n{list}"}}},
        {"strPcCardBuild", {{"char", "pcname"}, {"show", "\n{detail}"}}}, {"strPcCardRedo", {{"char", "pcname"}, {"show", "\n{detail}"}}},
        {"strPcCardShow", {{"char", "name"}, {"nick", "owner"}, {"type", ""}, {"show", "\n{detail}"}}},
        {"strPcGroupList", {{"show", "\n{list}"}}}, {"strPcNameNotExist", {{"char", "name"}}}, {"strPcNameExist", {{"char", "name"}}},
        {"strStModify", {{"change", "detail"}}}, {"strPropCleared", {{"char", "nick"}}},
        {"strPropList", {{"char", "pcname"}, {"show", "\n{detail}"}}},
        {"strRollMultiDice", {{"dice_exp", ""}}}, {"strRollMultiDiceReason", {{"dice_exp", ""}}},
        {"strRollInit", {{"char", "name"}, {"res", "roll"}}},
        {"strNameSet", {{"old_nick", "old"}, {"new_nick", "new"}}}, {"strNameDel", {{"old_nick", "old"}}}, {"strNameClr", {{"old_nick", "nick"}}},
        {"strGroupSetOn", {{"option", "term"}}}, {"strGroupSetOff", {{"option", "term"}}},
        {"strGroupSetDenied", {{"option", "term"}}}, {"strGroupSetNotExist", {{"option", "term"}}},
        {"strGroupBan", {{"member", "user"}, {"res", "minutes"}}}, {"strGroupUnban", {{"member", "user"}}},
        {"strGroupNotFound", {{"group_id", "group"}}},
        {"strGroupCardSet", {{"target", "user"}, {"card", "text"}}}, {"strGroupTitleSet", {{"target", "user"}, {"title", "text"}}},
        {"strUserTrustShow", {{"trust", "level"}}}, {"strUserTrusted", {{"trust", "level"}}}, {"strUserTrustIllegal", {{"trust", "level"}}},
        {"strLinkState", {{"link_info", "list"}}}, {"strLinkList", {{"link_list", "list"}}},
        {"strHlpSet", {{"key", "topic"}}}, {"strHlpReset", {{"key", "topic"}}},
        {"strHelpNotFound", {{"help_word", "topic"}}}, {"strHelpSuggestion", {{"help_word", "topic"}, {"res", "list"}}},
        {"strHelpRedirect", {{"help_word", "topic"}, {"redirect_key", "match"}, {"redirect_res", ""}}},
        {"strModList", {{"li", "\n{list}"}}}, {"strModOn", {{"mod", "name"}}}, {"strModOff", {{"mod", "name"}}},
        {"strModOnAlready", {{"mod", "name"}}}, {"strModOffAlready", {{"mod", "name"}}}, {"strModReload", {{"mod", "name"}}},
        {"strModDelete", {{"mod", "name"}}}, {"strModNotFound", {{"mod", "name"}}},
        {"strReplyList", {{"res", "list"}}},
    };
    static const Names none;
    const auto it = M.find(key);
    return it == M.end() ? none : it->second;
}

// References remain authored template nodes, not pre-rendered/interpolated
// values. This preserves sample, nesting, later edits, and persona resolution.
inline std::string normalizeLegacyReferences(std::string text) {
    for (const auto& [original, mapped] : msgKeyMap()) {
        const std::string from = "{" + original + "}", to = "{text:" + mapped + "}";
        size_t pos = 0;
        while ((pos = text.find(from, pos)) != std::string::npos) {
            if (sample_template::escaped(text, pos)) { pos += from.size(); continue; }
            text.replace(pos, from.size(), to); pos += to.size();
        }
    }
    return text;
}

// Only normalize placeholders whose destination runtime arguments were audited.
inline std::string normalizeLegacyTemplate(const std::string& key, std::string text) {
    for (const auto& [from, to] : legacyVariableNames(key)) {
        const std::string token = "{" + from + "}";
        // 带花括号的写法是整段替换：新版的列表不自带开头换行。
        const std::string value = to.empty() ? std::string() : to.find('{') != std::string::npos ? to : "{" + to + "}";
        size_t pos = 0;
        while ((pos = text.find(token, pos)) != std::string::npos) {
            if (sample_template::escaped(text, pos)) { pos += token.size(); continue; }
            auto insert = value;
            if (!insert.empty() && insert.front() == '\n' && (pos == 0 || text[pos - 1] == '\n')) insert.erase(0, 1);
            text.replace(pos, token.size(), insert); pos += insert.size();
        }
    }
    // 原版的旁观名单由程序接在这句话后面，新版放在同一条文案里。
    if (key == "strObList" && !text.empty() && text.find("{list}") == std::string::npos) text += "\n{list}";
    if (key == "strRollMultiDice" || key == "strRollMultiDiceReason")
        for (size_t pos; (pos = text.find("={res}")) != std::string::npos;) text.erase(pos, 1);
    const std::pair<const char*, const char*> generic[] = {
        {"{pc}", "{nick}"}, {"{strSelfName}", "{self}"},
        {"{deck_name}", "{name}"}, {"{game.log_name}", key.rfind("strLog", 0) == 0 ? "{log_name}" : "{name}"},
    };
    for (const auto& [from, to] : generic) {
        size_t pos = 0;
        while ((pos = text.find(from, pos)) != std::string::npos) {
            text.replace(pos, std::strlen(from), to);
            pos += std::strlen(to);
        }
    }
    return normalizeLegacyReferences(std::move(text));
}

/// 换名之后仍留在文案里、新版这条回复不会提供的原版变量。
inline std::vector<std::string> legacyLeftoverVariables(const std::vector<std::string>& used, const std::vector<std::string>& provided) {
    static const std::set<std::string> original = {
        "fork", "li", "mod", "mod_desc", "mod_detail", "mod_ver", "ex_ver", "err", "option", "opt_list", "char", "char1", "char2",
        "type", "new_type", "old_name", "new_name", "old_nick", "new_nick", "show", "change", "cnt", "help_word", "redirect_key",
        "redirect_res", "log_file", "log_url", "ret", "retry", "link_info", "link_list", "dice_exp", "deck_rest", "deck_cited",
        "group_id", "member", "trust", "table_name", "table_item", "user_nick", "lang", "stat", "res", "reason", "turn", "attr", "val"};
    std::vector<std::string> out;
    for (const auto& name : used)
        if (original.count(name) && std::find(provided.begin(), provided.end(), name) == provided.end()
            && std::find(out.begin(), out.end(), name) == out.end()) out.push_back(name);
    return out;
}

inline std::string v2KeyFor(const std::string& ourKey) {
    for (const auto& [orig, our] : msgKeyMap()) if (our == ourKey) return orig;
    return "";
}

}  // namespace dice::legacyv2
