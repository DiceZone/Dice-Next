#pragma once

#include <cctype>
#include <initializer_list>
#include <string>
#include <string_view>
#include <vector>

// 省略空格的写法里，仍需补上空格才能识别的那一部分。掷骰、检定与多数词指令自己
// 就能处理黏着的参数；这里只列出没有歧义的组合，其余一律原样返回。
namespace dice::command_spacing {

inline std::string lower(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    return text;
}

inline bool nonAscii(const std::string& text, size_t at) {
    return at < text.size() && static_cast<unsigned char>(text[at]) >= 0x80;
}

/// `new测试` -> `new 测试`：子指令后面直接跟着中文等非 ASCII 文字，或 `--选项`。
inline std::string subcommand(const std::string& args, std::initializer_list<std::string_view> names) {
    size_t end = 0;
    while (end < args.size() && std::isalpha(static_cast<unsigned char>(args[end]))) ++end;
    if (!nonAscii(args, end) && args.compare(end, 2, "--") != 0) return args;
    const auto word = lower(args.substr(0, end));
    for (const auto name : names)
        if (word == name) return args.substr(0, end) + " " + args.substr(end);
    return args;
}

/// `gamenew测试团` -> `game new 测试团`，`cast1` -> `cast 1`。@p body 不含指令前缀。
inline std::string command(const std::string& body) {
    struct Entry {
        std::string_view name;
        std::vector<std::string_view> subs;
        bool number = false;   // 可直接跟数字
        bool text = false;     // 可直接跟中文等文字
    };
    // .game over / close / exit / kick 影响整个团，仍须写空格。
    static const Entry entries[] = {
        {"feedback", {"list", "dev", "reply"}, false, true},
        {"fb", {"list", "dev", "reply"}, false, true},
        {"game", {"new", "open", "state", "join", "call", "set", "rou"}},
        {"plugin", {"list", "on", "off"}},
        {"system", {"info", "stats"}},
        {"jrrp", {"on", "off"}},
        {"cast", {}, true},
        {"ss", {"init", "set", "rest"}, true},
        {"ds", {"stat"}},
        {"jsr", {}, true},
        {"rsr", {}, true},
        {"ek", {}, true, true},
        {"find", {}, false, true},
        {"team", {"new", "add", "show", "set", "del", "rename", "sort", "call", "ra", "sc"}},
        {"bot", {"text", "log", "reply", "roll", "plugin"}},
    };
    const auto word = lower(body.substr(0, body.find_first_of(" \t\r\n")));
    for (const auto& entry : entries) {
        const size_t size = entry.name.size();
        if (word.size() <= size || word.compare(0, size, entry.name) != 0) continue;
        const std::string head = body.substr(0, size) + " ";
        if ((entry.number && std::isdigit(static_cast<unsigned char>(word[size]))) || (entry.text && nonAscii(word, size)))
            return head + body.substr(size);
        for (const auto sub : entry.subs) {
            const size_t end = size + sub.size();
            if (word.compare(size, sub.size(), sub) != 0) continue;
            if (word.size() == end) return head + body.substr(size);
            if (nonAscii(word, end)) return head + body.substr(size, sub.size()) + " " + body.substr(end);
        }
    }
    return body;
}

}  // namespace dice::command_spacing
