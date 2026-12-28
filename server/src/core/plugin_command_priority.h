#pragma once

#include <algorithm>
#include <cctype>
#include <string>
#include <string_view>
#include <unordered_set>

namespace dice::plugin_command_priority {

// Exact core names stay owned by Dice!Next. A plugin may still own a longer
// word (for example ram) even when a compact core parser recognizes its prefix
// (ra). This list intentionally contains command names, never aliases inferred
// from similarity.
inline bool isReservedCoreCommand(std::string word) {
    std::transform(word.begin(), word.end(), word.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    static const std::unordered_set<std::string> names = {
        "r", "h", "rh", "rs", "rsh", "rhs", "rdc", "rdx", "rav", "rcv", "rx", "ra", "rah", "rc", "rch",
        "rb", "rp", "ba", "bav", "rpmode", "ss", "cast", "longrest", "ds",
        "game", "coc", "cocs", "coc6", "coc6s", "coc7", "coc7s", "coc7r", "c7r", "setcoc7r",
        "cocd", "cocds", "coc6d", "coc6ds", "coc7d", "coc7ds", "dnd", "bot",
        "boton", "botoff", "blackqq", "blackgroup", "whitegroup", "whiteqq", "blackfriend",
        "strselfname", "strselfcall", "st", "sc",
        "ww", "dx", "favor", "jrrp", "mrrp", "zrrp", "ti", "li", "name", "gn", "en", "me",
        "ak", "nnn", "nn", "setcoc", "plugin", "system", "setsn", "setdnd",
        "set", "sleep", "draw", "drawh", "deck", "gacha", "helpdoc", "welcome", "dismiss",
        "ruleset", "notice", "alias", "a", "&", "trust", "admin", "master", "rules", "group", "reply",
        "cloud", "user", "bind", "info", "buff", "send", "feedback", "fb", "help", "text", "link",
        "init", "lang", "rule", "npc", "log", "hiy", "mod", "ai", "ob", "ri",
        "sn", "pc",
        "长休", "死亡豁免", "好感", "群内好感", "强制好感"
    };
    return names.count(word) != 0;
}

inline std::string lowerAscii(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}

// The longest core name that @p word starts with (`ra侦查60` -> `ra`), or empty.
inline std::string coreCommandPrefix(const std::string& word) {
    const auto lowered = lowerAscii(word);
    for (size_t length = lowered.size(); length > 0; --length)
        if (isReservedCoreCommand(lowered.substr(0, length))) return lowered.substr(0, length);
    return {};
}

// SealDice hands plugins the parsed command name and its arguments even when the
// player left out the space, so `.ra侦查60` reaches a hook as `ra` + `侦查60`.
// @p body is the text after the command prefix, of a command the core has handled.
inline std::string separatedCoreCommand(const std::string& body) {
    const auto word = body.substr(0, body.find_first_of(" \t\r\n"));
    const auto lowered = lowerAscii(word);
    // Names SealDice registers on their own while the core reads them as `r`.
    std::string name;
    for (const char* alias : {"roll", "rdh", "rd"})
        if (lowered.rfind(alias, 0) == 0) { name = alias; break; }
    if (const auto core = coreCommandPrefix(word); core.size() > name.size()) name = core;
    // Core commands that an installed plugin may take over. They are not reserved,
    // but must not be reported as `set rav` or `rs r`.
    for (const char* own : {"setrav", "setrule", "setww", "rsr", "dndx"})
        if (std::string_view(own).size() > name.size() && lowered.rfind(own, 0) == 0) name = own;
    if (name.empty()) return body;
    const auto rest = body.find_first_not_of(" \t\r\n", name.size());
    return rest == std::string::npos ? name : name + " " + body.substr(rest);
}

}  // namespace dice::plugin_command_priority
