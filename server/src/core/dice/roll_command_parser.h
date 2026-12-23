#pragma once

#include <dicescript/dicescript.h>

#include <array>
#include <cctype>
#include <limits>
#include <memory>
#include <regex>
#include <onedice/onedice.h>
#include <string>
#include <string_view>
#include <vector>

namespace dice::roll_command {

inline std::string toLowerAscii(std::string text) {
    for (char& ch : text) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    return text;
}

struct ParsedInput {
    std::string expression;
    std::string reason;
};

inline size_t scanLegacyTokenBytes(const std::string& input) {
    static constexpr std::array<std::string_view, 8> extendedTokens = {
        "优势", "優勢", "劣势", "劣勢", "＋", "－", "＊", "／"
    };

    size_t pos = 0;
    while (pos < input.size()) {
        const unsigned char ch = static_cast<unsigned char>(input[pos]);
        const bool asciiToken = std::isalnum(ch) ||
            ch == '+' || ch == '-' || ch == '*' || ch == '/' || ch == '^' ||
            ch == '%' || ch == '?' || ch == ':' ||
            ch == '<' || ch == '>' || ch == '&' || ch == '|' || ch == '!' ||
            ch == '(' || ch == ')' || ch == '[' || ch == ']' || ch == ',' || ch == '#';
        if (asciiToken) {
            ++pos;
            continue;
        }

        bool matched = false;
        for (const std::string_view token : extendedTokens) {
            if (input.compare(pos, token.size(), token.data(), token.size()) == 0) {
                pos += token.size();
                matched = true;
                break;
            }
        }
        if (!matched) break;
    }
    return pos;
}

/// `x` between two operands is the multiplication sign of the original Dice!
/// (`3d6x2`). Rewrites it to `*`, keeping the length, up to the first space.
inline std::string multiplySignAsterisk(std::string text) {
    const auto at = [&](size_t i) { return i < text.size() ? static_cast<unsigned char>(text[i]) : 0; };
    for (size_t i = 1; i < text.size() && !std::isspace(at(i)); ++i) {
        if (std::tolower(at(i)) != 'x' || !(std::isdigit(at(i - 1)) || text[i - 1] == ')')) continue;
        const bool die = std::tolower(at(i + 1)) == 'd' && std::isdigit(at(i + 2));
        if (std::isdigit(at(i + 1)) || at(i + 1) == '(' || die) text[i] = '*';
    }
    return text;
}

/// Find the leading roll expression while leaving a following reason untouched.
///
/// DiceScript deliberately supports Unicode identifiers, so `d测试` is a valid
/// identifier to that language. In a Dice! roll command, however, the historic
/// compact spelling `.rd测试` means "roll the default die, reason: 测试". Resolve
/// that one ambiguity with the legacy token scanner before asking DiceScript for
/// its longest prefix. Known Unicode dice modifiers remain expressions.
inline std::string readDiceToken(const std::string& text, bool compact = false) {
    const std::string input = multiplySignAsterisk(text);
    if (input.size() > 1 && (input[0] == 'd' || input[0] == 'D') &&
        static_cast<unsigned char>(input[1]) >= 0x80u) {
        return input.substr(0, scanLegacyTokenBytes(input));
    }
    // In the compact command spelling, ASCII text immediately after a bare d is
    // the reason (`.rdtest` = default die, reason "test"), not a DiceScript
    // identifier named dtest. Fate's dF token remains an expression.
    if (compact && input.size() > 1 && (input[0] == 'd' || input[0] == 'D') &&
        std::isalpha(static_cast<unsigned char>(input[1])) &&
        std::tolower(static_cast<unsigned char>(input[1])) != 'f') {
        return input.substr(0, 1);
    }

    if (!input.empty()) {
        dicescript_runtime_options options{};
        dicescript_default_runtime_options(&options);
        options.enable_dice_coc = 1;
        options.enable_dice_fate = 1;
        options.enable_dice_wod = 1;
        options.enable_dice_double_cross = 1;
        std::unique_ptr<dicescript_context, decltype(&dicescript_context_destroy)> context(
            dicescript_context_create(&options), &dicescript_context_destroy);
        dicescript_script_result parsed{};
        if (context && dicescript_context_validate_expression_prefix(
                context.get(), input.c_str(), &parsed) &&
            parsed.consumed_bytes != 0) {
            size_t consumed = parsed.consumed_bytes;
            if (consumed > input.size()) consumed = input.size();
            // DiceScript knows `df` but reads `4df` as `4d` followed by text.
            if (consumed < input.size() && std::tolower(static_cast<unsigned char>(input[consumed])) == 'f' &&
                std::tolower(static_cast<unsigned char>(input[consumed - 1])) == 'd')
                consumed = (std::max)(consumed, onedice::prefixLength(input));
            // A dependency regression must never leave a partial UTF-8 code unit
            // in the expression passed to an engine.
            while (consumed > 0 && consumed < input.size() &&
                   (static_cast<unsigned char>(input[consumed]) & 0xc0u) == 0x80u)
                --consumed;
            if (consumed != 0) return input.substr(0, consumed);
        }
    }

    return input.substr(0, scanLegacyTokenBytes(input));
}

inline std::string trimAsciiWhitespace(const std::string& input) {
    size_t begin = 0;
    while (begin < input.size() &&
           std::isspace(static_cast<unsigned char>(input[begin])))
        ++begin;
    size_t end = input.size();
    while (end > begin &&
           std::isspace(static_cast<unsigned char>(input[end - 1])))
        --end;
    return input.substr(begin, end - begin);
}

/// A DiceScript roll the way SealDice shows it: `d20+2=18[d20]+2=20`. A single
/// die or plain arithmetic has no process of its own.
inline std::string renderScriptDetail(const std::string& matched, const std::string& value, std::string detail) {
    // `b2`: the total and the dice already say everything.
    static const std::regex bonus("^[bBpP]\\d*$");
    const std::string open = "[" + matched + "=(";
    const size_t inner = detail.find(open);
    if (std::regex_match(matched, bonus) && inner != std::string::npos && detail.size() > 2 && detail.ends_with(")]"))
        detail = detail.substr(0, inner + 1) + detail.substr(inner + open.size(), detail.size() - inner - open.size() - 2) + "]";
    if (matched == value) return value;
    if (detail.size() > 400) detail = "[…]";
    return detail.empty() || detail == value ? matched + "=" + value : matched + "=" + detail + "=" + value;
}

/// DiceScript's detail omits the final total for composite expressions. Keep a
/// simple die trace concise (`2[2d1=1+1]` already starts with its result), but
/// append the numeric value to a composite trace (`2[2d1=1+1]+3=5`).
inline std::string renderNumericDetail(const std::string& value,
                                       const std::string& rawDetail) {
    const std::string detail = rawDetail.empty() ? value : rawDetail;
    if (detail.empty() || value.empty() || detail == value) return detail;
    bool valueWithAnnotations = detail.rfind(value + "[", 0) == 0;
    int depth = 0;
    if (valueWithAnnotations) {
        for (size_t i = value.size(); i < detail.size(); ++i) {
            if (detail[i] == '[') ++depth;
            else if (detail[i] == ']') {
                if (--depth < 0) { valueWithAnnotations = false; break; }
            } else if (depth == 0 &&
                       !std::isspace(static_cast<unsigned char>(detail[i]))) {
                valueWithAnnotations = false;
                break;
            }
        }
        if (depth != 0) valueWithAnnotations = false;
    }
    return valueWithAnnotations ? detail : detail + "=" + value;
}

inline bool isNumericResult(dicescript_value_type type) {
    return type == DICESCRIPT_VALUE_INT || type == DICESCRIPT_VALUE_FLOAT;
}

/// Split the compact leading syntax used by .ww/.dx from an optional reason.
/// Named parts (a/c/+) are consumed only when followed by a number, so a reason
/// such as "attack" is not mistaken for an `a` modifier. Double Cross also
/// accepts a negative final modifier; keep that opt-in so `.ww` semantics do not
/// change (`+N` there means extra successes, not arithmetic on the final value).
inline ParsedInput parsePoolInput(const std::string& input,
                                  bool allowNegativeModifier = false) {
    ParsedInput result;
    size_t pos = 0;
    while (pos < input.size() && std::isspace(static_cast<unsigned char>(input[pos]))) ++pos;
    const size_t poolBegin = pos;
    while (pos < input.size() && std::isdigit(static_cast<unsigned char>(input[pos]))) ++pos;
    if (pos == poolBegin) {
        result.reason = trimAsciiWhitespace(input);
        return result;
    }
    result.expression = input.substr(poolBegin, pos - poolBegin);
    bool hasNamedPart = false;
    bool hasLegacyLine = false;
    while (pos < input.size()) {
        const size_t checkpoint = pos;
        while (pos < input.size() && std::isspace(static_cast<unsigned char>(input[pos]))) ++pos;
        if (pos >= input.size()) break;

        const unsigned char current = static_cast<unsigned char>(input[pos]);
        const char part = static_cast<char>(std::tolower(current));
        if (part == 'a' || part == 'c' || part == '+' || (part == 'k' && !allowNegativeModifier) ||
            (allowNegativeModifier && part == '-')) {
            size_t number = pos + 1;
            while (number < input.size() && std::isspace(static_cast<unsigned char>(input[number]))) ++number;
            const size_t digits = number;
            while (number < input.size() && std::isdigit(static_cast<unsigned char>(input[number]))) ++number;
            if (number == digits) { pos = checkpoint; break; }
            result.expression.push_back(part);
            result.expression.append(input, digits, number - digits);
            hasNamedPart = true;
            pos = number;
            continue;
        }

        // Legacy `.ww N successLine` / `.dx N criticalLine` requires whitespace
        // before the second number and cannot be combined with named parts.
        if (!hasNamedPart && !hasLegacyLine && pos > checkpoint && std::isdigit(current)) {
            const size_t digits = pos;
            while (pos < input.size() && std::isdigit(static_cast<unsigned char>(input[pos]))) ++pos;
            result.expression.push_back(' ');
            result.expression.append(input, digits, pos - digits);
            hasLegacyLine = true;
            continue;
        }
        pos = checkpoint;
        break;
    }
    result.reason = trimAsciiWhitespace(input.substr(pos));
    return result;
}

struct DoubleCrossSpec {
    bool valid = false;
    int pool = 0;
    int critical = 10;
    int modifier = 0;
    bool hasModifier = false;
};

inline bool parseUnsignedInt(std::string_view token, int& value) {
    if (token.empty()) return false;
    int parsed = 0;
    for (const char ch : token) {
        if (!std::isdigit(static_cast<unsigned char>(ch))) return false;
        const int digit = ch - '0';
        if (parsed > ((std::numeric_limits<int>::max)() - digit) / 10) return false;
        parsed = parsed * 10 + digit;
    }
    value = parsed;
    return true;
}

/// Parse the canonical expression returned by parsePoolInput for `.dx/.rdx`.
/// The optional trailing +/-N is a fixed adjustment to the final Double Cross
/// value, not part of the critical line. Reject malformed or repeated modifiers
/// instead of silently accepting their numeric prefix through std::stoi.
inline DoubleCrossSpec parseDoubleCrossSpec(const std::string& expression) {
    DoubleCrossSpec result;
    std::string base = trimAsciiWhitespace(expression);
    if (base.empty()) return result;

    const size_t modifierPos = base.find_first_of("+-", 1);
    if (modifierPos != std::string::npos) {
        const std::string modifierToken = base.substr(modifierPos);
        int magnitude = 0;
        if (modifierToken.size() < 2 ||
            !parseUnsignedInt(std::string_view(modifierToken).substr(1), magnitude))
            return result;
        result.hasModifier = true;
        result.modifier = modifierToken.front() == '-' ? -magnitude : magnitude;
        base = trimAsciiWhitespace(base.substr(0, modifierPos));
    }

    const size_t criticalPos = base.find_first_of("cC");
    if (criticalPos != std::string::npos) {
        if (base.find_first_of("cC", criticalPos + 1) != std::string::npos) return result;
        const std::string poolToken = trimAsciiWhitespace(base.substr(0, criticalPos));
        const std::string criticalToken = trimAsciiWhitespace(base.substr(criticalPos + 1));
        if (!parseUnsignedInt(poolToken, result.pool) ||
            !parseUnsignedInt(criticalToken, result.critical))
            return result;
    } else {
        size_t split = 0;
        while (split < base.size() &&
               !std::isspace(static_cast<unsigned char>(base[split])))
            ++split;
        const std::string poolToken = base.substr(0, split);
        if (!parseUnsignedInt(poolToken, result.pool)) return result;
        if (split < base.size()) {
            const std::string criticalToken = trimAsciiWhitespace(base.substr(split));
            if (!parseUnsignedInt(criticalToken, result.critical)) return result;
        }
    }

    result.valid = result.pool > 0;
    return result;
}

inline bool hasNonDigit(const std::string& input) {
    if (input.empty()) return false;
    for (const char ch : input)
        if (!std::isdigit(static_cast<unsigned char>(ch))) return true;
    return false;
}

/// Split the already-trimmed text after `.r` into expression and reason. This
/// runs before expression-engine selection, so switching modes cannot change the
/// compact-reason interpretation.
inline ParsedInput parse(const std::string& input, bool compact = true) {
    // Dice! multi-roll syntax is a command-level prefix, not an expression
    // operator. Parse it before DiceScript can stop at `N#` and misclassify
    // the following dice expression as the reason.
    size_t countEnd = 0;
    while (countEnd < input.size() &&
           std::isdigit(static_cast<unsigned char>(input[countEnd])))
        ++countEnd;
    if (countEnd > 0 && countEnd < input.size() && input[countEnd] == '#') {
        size_t expressionBegin = countEnd + 1;
        while (expressionBegin < input.size() &&
               std::isspace(static_cast<unsigned char>(input[expressionBegin])))
            ++expressionBegin;
        const std::string tail = input.substr(expressionBegin);
        const std::string tailToken = readDiceToken(tail, true);
        ParsedInput result;
        result.expression = input.substr(0, countEnd + 1);
        if (hasNonDigit(tailToken)) {
            result.expression += tailToken;
            result.reason = trimAsciiWhitespace(tail.substr(tailToken.size()));
        } else {
            result.reason = trimAsciiWhitespace(tail);
        }
        return result;
    }

    // `.rd 理由`：d 后直接是空格时只取 d（默认骰），后面整段都是理由。原版 Dice! 读表达式
    // 遇到空格即停；DiceScript 却会把 `d 1次掷骰` 接成 `d1`，掷出一面骰并截掉理由开头。
    if (input.size() > 1 && (input[0] == 'd' || input[0] == 'D') &&
        std::isspace(static_cast<unsigned char>(input[1]))) {
        ParsedInput result;
        result.reason = trimAsciiWhitespace(input.substr(1));
        return result;
    }

    const std::string diceToken = readDiceToken(input, compact);
    ParsedInput result;
    if (hasNonDigit(diceToken)) {
        result.expression = diceToken;
        result.reason = trimAsciiWhitespace(input.substr(diceToken.size()));
    } else {
        result.reason = input;
    }
    if (result.expression == "d" || result.expression == "D")
        result.expression.clear();
    return result;
}

/// The same split when the built-in engine is the only one. Like the original
/// Dice!, it stops at the first character that is no part of a dice expression,
/// so `4d6q1` is `4d6` with the reason `q1`.
inline ParsedInput parseNative(const std::string& input, bool compact = true) {
    const std::string text = multiplySignAsterisk(input);
    size_t end = 0, digits = 0;
    std::vector<size_t> open;
    for (; end < text.size(); ++end) {
        const char ch = static_cast<char>(std::tolower(static_cast<unsigned char>(text[end])));
        if (ch == '(') open.push_back(end);
        else if (ch == ')') {
            if (open.empty()) break;
            open.pop_back();
        } else if (std::isdigit(static_cast<unsigned char>(ch))) ++digits;
        else if (ch == '\0' || std::string_view("dkpbf+-*/#").find(ch) == std::string_view::npos) break;
    }
    if (!open.empty()) end = open.front();
    // "back", "dtest": a word, not dice.
    if (digits == 0 && end < text.size() && std::isalpha(static_cast<unsigned char>(text[end])))
        end = compact && (text[0] == 'd' || text[0] == 'D') ? 1 : 0;
    ParsedInput result;
    result.expression = text.substr(0, end);
    if (!hasNonDigit(result.expression)) return {std::string(), input};
    result.reason = trimAsciiWhitespace(input.substr(end));
    if (result.expression == "d" || result.expression == "D") result.expression.clear();
    return result;
}

/// `.rdtest`: a bare d written against a word is the default die plus a reason.
inline bool isBareDieWithWord(const std::string& text) {
    static const std::regex word("^[dD](?!f$|F$|kh|kl|dh|dl|min|max)[A-Za-z]([A-Za-z]|$)");
    return std::regex_search(text, word);
}

/// `d20优势` in OneDice notation (`2D20kh`): one die becomes two, more dice keep
/// their count, and omitted faces are @p faces.
inline std::string oneDiceAdvantage(const std::string& text, int faces) {
    static const std::regex form("(^|[-+*/]\\s*)(\\d*)[dD](\\d*)\\s*(优势|劣势|優勢|劣勢)");
    std::string out, rest = text;
    for (std::smatch match; std::regex_search(rest, match, form); rest = match.suffix().str()) {
        const std::string count = match[2].str().empty() || match[2].str() == "1" ? "2" : match[2].str();
        const bool best = match[4].str() == "优势" || match[4].str() == "優勢";
        out += match.prefix().str() + match[1].str() + count + "D"
            + (match[3].str().empty() ? std::to_string(faces) : match[3].str()) + (best ? "kh" : "kl");
    }
    return out + rest;
}

/// End of the value that `.st` reads from @p begin: numbers, dice, parentheses and
/// operators, never the name of the next attribute (`敏捷55dex55`). A slash between
/// plain numbers (`hp4/10`) separates the maximum, so it only divides when
/// @p modifier is set and dice or parentheses came before it.
inline size_t amountEnd(const std::string& text, size_t begin, bool modifier) {
    const auto at = [&](size_t i) {
        return i < text.size() ? static_cast<char>(std::tolower(static_cast<unsigned char>(text[i]))) : '\0';
    };
    const auto digit = [&](size_t i) { return std::isdigit(static_cast<unsigned char>(at(i))) != 0; };
    const auto number = [&](size_t& i) { const size_t from = i; while (digit(i)) ++i; return i > from; };
    const auto group = [&](size_t& i) {
        int depth = 0;
        for (size_t k = i; k < text.size() && at(k) != ' ' && at(k) != '|'; ++k) {
            if (at(k) == '(') ++depth;
            else if (at(k) == ')' && --depth == 0) { i = k + 1; return true; }
        }
        return false;
    };
    bool composite = false;
    const auto operand = [&](size_t& i) {
        size_t k = i;
        bool value = number(k);
        if (!value && at(k) == '(' && group(k)) value = composite = true;
        if (at(k) == 'd') {
            size_t faces = k + 1;
            const bool sided = number(faces) || (at(faces) == '(' && group(faces));
            if (sided || (value && (at(faces) == '\0' || at(faces) == ' ' || at(faces) == '|'))) {
                k = faces; value = composite = true;
                for (bool more = true; more;) {
                    more = false;
                    for (const std::string_view part : {"min", "max", "kh", "kl", "dh", "dl", "k", "q", "p", "b"}) {
                        size_t count = k + part.size();
                        if (at(k) == '\0' || toLowerAscii(text.substr(k, part.size())) != part || !number(count)) continue;
                        k = count; more = true;
                        break;
                    }
                }
            }
        }
        if (value) i = k;
        return value;
    };
    size_t end = begin;
    if (!operand(end)) return begin;
    while (true) {
        const char op = at(end);
        size_t next = end + 1;
        if (!(op == '+' || op == '-' || op == '*' || op == '^' || op == '%' || (op == '/' && modifier && composite))) break;
        if (op == '*' && at(next) == '*') ++next;
        if (!operand(next)) break;
        end = next;
    }
    return end;
}

}  // namespace dice::roll_command
