#pragma once

#include <string>
#include <vector>

namespace dice {

enum class DiceFailureKind {
    kNone,
    kUnsupportedSyntax,
    kEvaluation,
};

/**
 * @brief Result of a dice roll operation.
 *
 * Fields:
 *   - expression:       The original dice expression string
 *   - individualResults: Each die's individual face value
 *   - modifiedTotal:    Total after applying modifiers (e.g., ±N)
 *   - detail:           Human-readable breakdown (e.g. "2d6+3 = [4, 2] + 3 = 9")
 *   - formattedOutput:  Final formatted string for chat output
 *   - error:            Non-empty if the roll failed
 *   - errorCode:        Numeric API error code (0 = success)
 */
struct DiceResult {
    std::string expression;
    std::vector<int> individualResults;
    int modifiedTotal = 0;
    std::string detail;
    std::string formattedOutput;
    std::string error;
    int errorCode = 0;
    DiceFailureKind failureKind = DiceFailureKind::kNone;

    bool ok() const noexcept { return error.empty(); }

    static DiceResult success(
        const std::string& expr,
        const std::vector<int>& results,
        int modTotal,
        const std::string& detailStr,
        const std::string& formattedStr);

    /**
     * @brief Create an error result.
     * @param expr       The expression that caused the error.
     * @param errorMsg   Human-readable error description.
     * @param code       Numeric error code (e.g., 2001 for invalid expression).
     */
    static DiceResult failure(
        const std::string& expr,
        const std::string& errorMsg,
        int code = 2001,
        DiceFailureKind kind = DiceFailureKind::kUnsupportedSyntax);
};

inline DiceResult DiceResult::success(
    const std::string& expr,
    const std::vector<int>& results,
    int modTotal,
    const std::string& detailStr,
    const std::string& formattedStr) {

    DiceResult r;
    r.expression = expr;
    r.individualResults = results;
    r.modifiedTotal = modTotal;
    r.detail = detailStr;
    r.formattedOutput = formattedStr;
    return r;
}

inline DiceResult DiceResult::failure(
    const std::string& expr,
    const std::string& errorMsg,
    int code,
    DiceFailureKind kind) {

    DiceResult r;
    r.expression = expr;
    r.error = errorMsg;
    r.errorCode = code;
    r.failureKind = kind;
    return r;
}

}  // namespace dice
