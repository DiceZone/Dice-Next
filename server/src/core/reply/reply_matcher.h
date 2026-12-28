#pragma once

#include <string>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <utility>
#include "../../common/types.h"

namespace dice {
struct RegexResult;

/**
 * @brief Reply rule matching engine.
 *
 * Matching strategies:
 *   1. keyword — FULL-TEXT exact match, case-insensitive
 *                （整条消息与关键词完全相等，对齐原版 Match 模式；
 *                「出现在消息里即可」请用 search）
 *   2. prefix  — input starts with pattern (case-insensitive)
 *   3. regex   — time-bounded ECMAScript regex, matching the whole message
 *   4. search  — case-insensitive containment (anywhere)
 *   5. suffix  — input ends with pattern (case-insensitive)
 *   6. similar — 与关键词相似（最长公共子序列占比不低于 70%）
 *   7. exclude / length — 限制条件：不包含关键词、消息字数在范围内
 *
 * All matching functions return true if the input matches
 * the given pattern according to the respective strategy.
 */
class ReplyMatcher {
public:
    ReplyMatcher() = default;

    /// 正则长度上限：400 UTF-8 字节；执行时另设时限防 ReDoS。
    static constexpr size_t kMaxRegexLen = 400;

    /**
     * @brief 校验一个正则是否可用（长度 + 可编译）。保存规则前调用，
     *        别让写错的正则静默变成永不命中的死规则。
     * @param err  非空时写入失败原因。
     */
    static bool validateRegex(const std::string& pattern, std::string* err = nullptr);

    /// Shared whole-message matching and captures for dispatch and rendering.
    static RegexResult regexMatch(const std::string& input, const std::string& pattern);

    /**
     * @brief Unified entry point: dispatch to the correct
     *        strategy based on the MatchType enum.
     *
     * @param input      The raw user message text.
     * @param rule       The reply rule (contains matchType and matchContent).
     * @param matchType  Optional override for the match strategy.
     * @return true if the input matches.
     */
    bool match(const std::string& input, const std::string& matchContent,
               MatchType matchType) const;

    /// 限制条件只用来排除消息，不论条件之间是「任一」还是「全部」都必须满足。
    static bool isRestriction(MatchType type) { return type == MatchType::kExclude || type == MatchType::kLength; }
    /// 「5-20」「>=5」「<=20」「5」；写法无效时返回空。
    static std::optional<std::pair<size_t, size_t>> lengthRange(const std::string& text);
    /// 0～1，按字符比较，忽略英文大小写。
    static double similarity(const std::string& a, const std::string& b);

    /**
     * @brief Full-text exact match (case-insensitive). 原版 Match 语义。
     */
    bool matchKeyword(const std::string& input, const std::string& keyword) const;

    /**
     * @brief Prefix match — input starts with the given prefix.
     */
    bool matchPrefix(const std::string& input, const std::string& prefix) const;

    /**
     * @brief Time-bounded ECMAScript regular expression match.
     *        Default flavor: ECMAScript.
     */
    bool matchRegex(const std::string& input, const std::string& pattern) const;

    /**
     * @brief Fuzzy search — the term appears anywhere in the
     *        input (case-insensitive).
     */
    bool matchSearch(const std::string& input, const std::string& term) const;

private:
    // Simple helper: case-insensitive substring match
    static bool icontains(const std::string& haystack, const std::string& needle);
};

}  // namespace dice
