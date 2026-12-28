#pragma once

#include <array>
#include <cctype>
#include <string>
#include <string_view>
#include <utility>

namespace dice::card_text {

/// 录卡内容里的全角数字与符号改成半角；数值后面的逗号、顿号、分号是两项之间的分隔。引号内的文字不变。
inline std::string halfWidth(const std::string& text) {
    static constexpr std::array<std::pair<std::string_view, char>, 12> marks{{
        {"＋", '+'}, {"－", '-'}, {"＝", '='}, {"：", ':'}, {"＆", '&'}, {"＊", '*'}, {"／", '/'},
        {"（", '('}, {"）", ')'}, {"，", ' '}, {"、", ' '}, {"；", ' '}}};
    std::string out;
    char quote = 0;
    int depth = 0;
    for (size_t p = 0; p < text.size();) {
        char c = text[p];
        size_t width = 1;
        if (!quote) {
            const bool number = !out.empty() && !depth && (std::isdigit(static_cast<unsigned char>(out.back())) || out.back() == ')');
            for (const auto& [mark, ascii] : marks)
                if ((ascii != ' ' || number) && text.compare(p, mark.size(), mark) == 0) { c = ascii; width = mark.size(); break; }
            // ０-９ = EF BC 90 … EF BC 99
            if (width == 1 && text.compare(p, 2, "\xef\xbc") == 0 && p + 2 < text.size()
                && static_cast<unsigned char>(text[p + 2]) >= 0x90 && static_cast<unsigned char>(text[p + 2]) <= 0x99) {
                c = static_cast<char>('0' + (static_cast<unsigned char>(text[p + 2]) - 0x90));
                width = 3;
            }
        }
        if (c == '\'' || c == '"') quote = quote == c ? 0 : quote ? quote : c;
        else if (!quote && c == '(') ++depth;
        else if (!quote && c == ')' && depth) --depth;
        out += c;
        p += width;
    }
    return out;
}

}  // namespace dice::card_text
