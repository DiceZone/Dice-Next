#pragma once

#include "dice_token.h"
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <cstdint>

namespace dice {

// ─── Forward declarations ────────────────────────────────────

struct DiceResult;

/**
 * @brief AST (Abstract Syntax Tree) node for dice expressions.
 *
 * Supports:
 *   - XdY (dice roll):          left = count, right (or diceSides) = sides
 *   - Arithmetic:                operator = '+', '-', '*', '/'
 *   - Unary minus:               operator = '~' (negate)
 *   - Literal number:            value field
 *   - Compound:                  left = sub-expression for dice count (e.g., (2d6+1)d8)
 */
struct ASTNode {
    enum class Kind {
        kNumber,
        kDiceRoll,
        kBinaryOp,
        kUnaryMinus,
        kKeepHighest,   // left = the dice roll, right = how many dice to keep
        kBonusPenalty,  // op = 'b' / 'p', left = number of extra tens dice
        kFudge,         // left = number of fudge dice
    };

    Kind kind = Kind::kNumber;
    char op = '\0';           // Binary operator or '~' for unary minus

    std::unique_ptr<ASTNode> left;
    std::unique_ptr<ASTNode> right;

    int value = 0;             // For kNumber
    int diceSides = 0;         // For kDiceRoll (alternative to right child)
    int depth = 1;             // Levels below and including this node

    ASTNode() = default;

    static std::unique_ptr<ASTNode> makeNumber(int val);
    static std::unique_ptr<ASTNode> makeDiceRoll(std::unique_ptr<ASTNode> count, std::unique_ptr<ASTNode> sides);
    static std::unique_ptr<ASTNode> makeBinaryOp(char op, std::unique_ptr<ASTNode> l, std::unique_ptr<ASTNode> r);
    static std::unique_ptr<ASTNode> makeUnaryMinus(std::unique_ptr<ASTNode> operand);
    static std::unique_ptr<ASTNode> makeSpecial(Kind kind, char op, std::unique_ptr<ASTNode> l,
                                                std::unique_ptr<ASTNode> r = nullptr);
};

/// Per-roll context of an expression.
struct DiceExpressionOptions {
    int defaultFaces = 100;                  ///< Faces of a die written without them (`2d+3`).
    std::string bonusLabel = "奖励骰";
    std::string penaltyLabel = "惩罚骰";
};

/**
 * @brief Recursive-descent parser for dice expressions.
 *
 * Grammar (simplified):
 *   Expression  → Term (('+' | '-') Term)*
 *   Term        → Factor (('*' | '/') Factor)*
 *   Factor      → NUMBER | '(' Expression ')' | DiceExpr
 *   DiceExpr    → Factor DICE_OP (Factor [KEEP Factor] | FUDGE) | (BONUS | PENALTY) [Factor]
 *
 * All dice rolls use an externally supplied random-number generator.
 * The parser supports:
 *   - Basic:         2d6, 1d100
 *   - With modifier: 2d6+3, 4d8-2
 *   - Multiplication: 2d6*2
 *   - Nested dice:   (1d10)d10, (2d6+1)d8
 *   - Parentheses:   2d(4+2), (2d10+5)*2
 *   - Multiple dice: 2d6+3d8
 *   - Simple constant: 42 (treated as literal)
 *   - Original Dice! forms: 4d6k3 (keep highest), b2 / p2 (bonus / penalty dice),
 *     4dF (fudge dice), 3d6x2, and omitted parts (d+5, 2d+3, 4d6k, dF, 2f)
 */
class DiceExpression {
public:
    using RandomFunc = std::function<int(int sides)>;

    /**
     * @brief Construct with a random-number generator.
     * @param randomFn  Takes sides (N), returns uniform [1, N].
     */
    explicit DiceExpression(RandomFunc randomFn, bool checkedArithmetic = false);

    /**
     * @brief Parse and evaluate a dice expression.
     * @param input  Raw input string (e.g., "2d6+3", "(1d10)d8").
     * @return DiceResult with the evaluated result.
     */
    DiceResult evaluate(const std::string& input, const DiceExpressionOptions& options = {});

private:
    RandomFunc randomFn_;
    bool checkedArithmetic_ = false;
    int checkedValue(int64_t value) const;
    std::vector<DiceToken> tokens_;
    size_t pos_ = 0;
    int nesting_ = 0;
    std::string lastExpression_;
    DiceExpressionOptions options_;

    // ─── Lexer ────────────────────────────────────────────────

    /**
     * @brief Tokenize the input string into a vector of DiceToken.
     * @param input  Raw input string.
     * @return Vector of tokens.
     */
    std::vector<DiceToken> tokenize(const std::string& input);

    // ─── Recursive-descent parser ─────────────────────────────

    DiceToken peek() const;
    DiceToken advance();
    bool match(TokenType type);
    DiceToken expect(TokenType type);

    std::unique_ptr<ASTNode> parseExpression();
    std::unique_ptr<ASTNode> parseTerm();
    std::unique_ptr<ASTNode> parseFactor();
    std::unique_ptr<ASTNode> parsePrimary();

    // ─── Faithful formatting (mirrors original Dice! RD::FormCompleteString) ──

    /// Value + "separated" rendering of a subtree (dice expanded as r1+r2+...).
    struct RenderResult {
        int value = 0;
        std::string sep;
        std::string displayOverride;
        /// Binding of @c sep's outermost operator, so callers add the brackets
        /// the AST implies: 1 = +/-, 2 = ×/÷, 3 = negation, 4 = atom.
        int precedence = 4;
    };

    /// Roll + render a subtree. @p parenDice wraps multi-die groups in ().
    RenderResult renderEval(const ASTNode* node, bool parenDice, std::vector<int>& results);
    /// The dice of @p node (kDiceRoll), of which the @p keep highest count (0 = all).
    RenderResult renderDice(const ASTNode* node, const ASTNode* keep, bool parenDice, std::vector<int>& results);
    RenderResult renderBonusPenalty(const ASTNode* node, std::vector<int>& results);
    RenderResult renderFudge(const ASTNode* node, std::vector<int>& results);

    /// Flatten the top-level additive spine into signed terms (for the "combined" stage).
    void flattenAdditive(const ASTNode* node, bool negative,
                         std::vector<std::pair<bool, const ASTNode*>>& out);

    /// Uppercase the dice operators and spell out what the original Dice! lets the
    /// user omit: "2d+3" → "2D100+3", "4d6k" → "4D6K1", "f" → "4DF", "3d6x2" → "3D6*2".
    static std::string normalizeDisplay(const std::string& input, int defaultFaces);

    /// Insert an implicit "1" before a bare leading/standalone 'd' so the parser
    /// accepts "d100" the way the original does ("d100" → "1d100").
    static std::string preprocessForParse(const std::string& input);

    // ─── Helpers ──────────────────────────────────────────────

    std::string formatDetail(const std::string& expr,
                             const std::vector<int>& results,
                             int total, int modified);
};

}  // namespace dice
