#include "reply_matcher.h"
#include "../../common/logger.h"
#include "../../common/bounded_regex.h"

#include <algorithm>
#include <cctype>
#include <vector>

namespace dice {

// ═══════════════════════════════════════════════════════════════
// Case-insensitive helpers
// ═══════════════════════════════════════════════════════════════

bool ReplyMatcher::icontains(const std::string& haystack, const std::string& needle) {
    if (needle.empty()) return true;
    if (haystack.size() < needle.size()) return false;

    auto it = std::search(
        haystack.begin(), haystack.end(),
        needle.begin(), needle.end(),
        [](unsigned char a, unsigned char b) {
            return std::tolower(a) == std::tolower(b);
        }
    );
    return it != haystack.end();
}

// ═══════════════════════════════════════════════════════════════
// Unified entry
// ═══════════════════════════════════════════════════════════════

/// 按 UTF-8 字符拆开，英文字母转成小写。
static std::vector<std::string> characters(const std::string& text) {
    std::vector<std::string> out;
    for (const unsigned char c : text) {
        if ((c & 0xC0) != 0x80 || out.empty()) out.emplace_back();
        out.back() += static_cast<char>(c < 0x80 ? std::tolower(c) : c);
    }
    return out;
}

double ReplyMatcher::similarity(const std::string& a, const std::string& b) {
    const auto left = characters(a), right = characters(b);
    if (left.empty() || right.empty() || left.size() > right.size() * 2 || right.size() > left.size() * 2 || right.size() > 400) return 0;
    std::vector<size_t> row(right.size() + 1);   // 最长公共子序列
    for (const auto& character : left) {
        size_t diagonal = 0;
        for (size_t i = 1; i <= right.size(); ++i) {
            const size_t above = row[i];
            row[i] = character == right[i - 1] ? diagonal + 1 : (std::max)(row[i], row[i - 1]);
            diagonal = above;
        }
    }
    return 2.0 * static_cast<double>(row.back()) / static_cast<double>(left.size() + right.size());
}

std::optional<std::pair<size_t, size_t>> ReplyMatcher::lengthRange(const std::string& text) {
    std::string spec;
    for (const char c : text) if (c != ' ') spec += c;
    const auto number = [](const std::string& digits) -> std::optional<size_t> {
        if (digits.empty() || digits.size() > 6 || digits.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
        return std::stoul(digits);
    };
    const auto dash = spec.find('-');
    auto low = number(spec.substr(0, dash)), high = dash == std::string::npos ? low : number(spec.substr(dash + 1));
    if (spec.starts_with(">=")) { low = number(spec.substr(2)); high = 1000000; }
    if (spec.starts_with("<=")) { low = 0; high = number(spec.substr(2)); }
    return low && high && *low <= *high ? std::optional(std::pair{*low, *high}) : std::nullopt;
}

bool ReplyMatcher::match(const std::string& input,
                          const std::string& matchContent,
                          MatchType matchType) const {

    DICE_LOG_TRACE("ReplyMatcher: matching input (len={}) with type {} pattern='{}'",
        input.size(), matchTypeToString(matchType),
        matchContent.size() > 50 ? matchContent.substr(0, 50) + "..." : matchContent);

    switch (matchType) {
        case MatchType::kKeyword:
            return matchKeyword(input, matchContent);
        case MatchType::kPrefix:
            return matchPrefix(input, matchContent);
        case MatchType::kRegex:
            return matchRegex(input, matchContent);
        case MatchType::kSearch:
            return matchSearch(input, matchContent);
        case MatchType::kSuffix:
            return input.size() >= matchContent.size() && matchKeyword(input.substr(input.size() - matchContent.size()), matchContent);
        case MatchType::kExclude:
            return !icontains(input, matchContent);
        case MatchType::kSimilar:
            return similarity(input, matchContent) >= 0.7;
        case MatchType::kLength: {
            const auto range = lengthRange(matchContent);
            const auto length = characters(input).size();
            return range && length >= range->first && length <= range->second;
        }
    }

    DICE_LOG_WARN("ReplyMatcher: unknown match type, defaulting to keyword");
    return matchKeyword(input, matchContent);
}

// ═══════════════════════════════════════════════════════════════
// Strategy implementations
// ═══════════════════════════════════════════════════════════════

bool ReplyMatcher::matchKeyword(const std::string& input,
                                 const std::string& keyword) const {
    // Exact match (case-insensitive)
    if (input.size() != keyword.size()) return false;
    return std::equal(
        input.begin(), input.end(),
        keyword.begin(),
        [](unsigned char a, unsigned char b) {
            return std::tolower(a) == std::tolower(b);
        }
    );
}

bool ReplyMatcher::matchPrefix(const std::string& input,
                                const std::string& prefix) const {
    // Input starts with prefix (case-insensitive)
    if (prefix.size() > input.size()) return false;
    return std::equal(
        prefix.begin(), prefix.end(),
        input.begin(),
        [](unsigned char a, unsigned char b) {
            return std::tolower(a) == std::tolower(b);
        }
    );
}

bool ReplyMatcher::validateRegex(const std::string& pattern, std::string* err) {
    if (pattern.empty()) { if (err) *err = "empty pattern"; return false; }
    if (pattern.size() > kMaxRegexLen) {
        if (err) *err = "pattern too long (max " + std::to_string(kMaxRegexLen) + " bytes)";
        return false;
    }
    const auto result = boundedRegex(pattern, "", RegexMode::Full, true);
    if (err) *err = result.error;
    return result.error.empty();
}

bool ReplyMatcher::matchRegex(const std::string& input,
                               const std::string& pattern) const {
    return regexMatch(input, pattern).matched;
}

RegexResult ReplyMatcher::regexMatch(const std::string& input, const std::string& pattern) {
    if (pattern.size() > kMaxRegexLen)
        return {false, {}, "pattern too long (max " + std::to_string(kMaxRegexLen) + " bytes)"};
    return boundedRegex(pattern, input, RegexMode::Full);
}

bool ReplyMatcher::matchSearch(const std::string& input,
                                const std::string& term) const {
    // Fuzzy containment: the term appears anywhere in the input
    return icontains(input, term);
}

}  // namespace dice
