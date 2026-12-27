#include "dice_expression.h"
#include "dice_result.h"
#include "../../common/errors.h"

#include <algorithm>
#include <map>
#include <sstream>
#include <cctype>
#include <iomanip>
#include <stdexcept>
#include <cstdint>
#include <limits>

namespace dice {

namespace {

std::string unexpectedInputUnit(const std::string& input, size_t offset) {
    const unsigned char first = static_cast<unsigned char>(input[offset]);
    if (first < 0x80u) return std::string("character '") + input[offset] + "'";

    size_t length = 0;
    if (first >= 0xc2u && first <= 0xdfu) length = 2;
    else if (first >= 0xe0u && first <= 0xefu) length = 3;
    else if (first >= 0xf0u && first <= 0xf4u) length = 4;

    bool valid = length != 0 && offset + length <= input.size();
    for (size_t i = 1; valid && i < length; ++i)
        valid = (static_cast<unsigned char>(input[offset + i]) & 0xc0u) == 0x80u;
    if (valid && length == 3) {
        const unsigned char second = static_cast<unsigned char>(input[offset + 1]);
        valid = (first != 0xe0u || second >= 0xa0u) &&
                (first != 0xedu || second <= 0x9fu);
    } else if (valid && length == 4) {
        const unsigned char second = static_cast<unsigned char>(input[offset + 1]);
        valid = (first != 0xf0u || second >= 0x90u) &&
                (first != 0xf4u || second <= 0x8fu);
    }
    if (valid)
        return std::string("character '") + input.substr(offset, length) + "'";

    std::ostringstream escaped;
    escaped << "byte 0x" << std::uppercase << std::hex << std::setw(2)
            << std::setfill('0') << static_cast<unsigned int>(first);
    return escaped.str();
}

// Precedence of a rendered fragment (see RenderResult::precedence).
constexpr int kAdditive = 1;
constexpr int kMultiplicative = 2;
constexpr int kNegation = 3;
constexpr int kAtom = 4;

std::string bracketed(const std::string& text) { return "(" + text + ")"; }

// A fragment written after an operator must not start with its own minus:
// "5-(-1)", never "5--1".
bool leadingMinus(const std::string& text) { return !text.empty() && text.front() == '-'; }

constexpr int kMaxDice = 1000;
constexpr size_t kSortAbove = 20;       // the original lists larger rolls in ascending order
constexpr size_t kMaxExpansion = 256;   // and leaves out expansions longer than this
// Parsing, evaluation and destruction recurse with the expression. Input comes from
// chat messages, so the depth is limited well below what a 512 KiB stack can hold.
constexpr int kMaxDepth = 150;

[[noreturn]] void throwTooDeep() {
    throw AppException(ApiErrorCode::kDiceInvalidExpression, "expression is nested too deeply");
}

std::unique_ptr<ASTNode> withDepth(std::unique_ptr<ASTNode> node) {
    node->depth = 1 + std::max(node->left ? node->left->depth : 0, node->right ? node->right->depth : 0);
    if (node->depth > kMaxDepth) throwTooDeep();
    return node;
}

void requireDiceCount(int count) {
    if (count < 0)
        throw AppException(ApiErrorCode::kDiceInvalidExpression,
            "dice count cannot be negative: " + std::to_string(count));
    if (count > kMaxDice)
        throw AppException(ApiErrorCode::kDiceInvalidExpression,
            "cannot roll more than 1000 dice: " + std::to_string(count));
}

}  // namespace


// ═══════════════════════════════════════════════════════════════
// ASTNode factory methods
// ═══════════════════════════════════════════════════════════════

std::unique_ptr<ASTNode> ASTNode::makeNumber(int val) {
    auto n = std::make_unique<ASTNode>();
    n->kind = Kind::kNumber;
    n->value = val;
    return n;
}

std::unique_ptr<ASTNode> ASTNode::makeDiceRoll(
    std::unique_ptr<ASTNode> count,
    std::unique_ptr<ASTNode> sides) {
    auto n = std::make_unique<ASTNode>();
    n->kind = Kind::kDiceRoll;
    n->left = std::move(count);
    n->right = std::move(sides);
    return withDepth(std::move(n));
}

std::unique_ptr<ASTNode> ASTNode::makeBinaryOp(
    char op,
    std::unique_ptr<ASTNode> l,
    std::unique_ptr<ASTNode> r) {
    auto n = std::make_unique<ASTNode>();
    n->kind = Kind::kBinaryOp;
    n->op = op;
    n->left = std::move(l);
    n->right = std::move(r);
    return withDepth(std::move(n));
}

std::unique_ptr<ASTNode> ASTNode::makeSpecial(Kind kind, char op, std::unique_ptr<ASTNode> l,
                                              std::unique_ptr<ASTNode> r) {
    auto n = std::make_unique<ASTNode>();
    n->kind = kind;
    n->op = op;
    n->left = std::move(l);
    n->right = std::move(r);
    return withDepth(std::move(n));
}

std::unique_ptr<ASTNode> ASTNode::makeUnaryMinus(
    std::unique_ptr<ASTNode> operand) {
    auto n = std::make_unique<ASTNode>();
    n->kind = Kind::kUnaryMinus;
    n->op = '~';
    n->left = std::move(operand);
    return withDepth(std::move(n));
}

// ═══════════════════════════════════════════════════════════════
// DiceExpression implementation
// ═══════════════════════════════════════════════════════════════

DiceExpression::DiceExpression(RandomFunc randomFn, bool checkedArithmetic)
    : randomFn_(std::move(randomFn)), checkedArithmetic_(checkedArithmetic) {
}

int DiceExpression::checkedValue(int64_t value) const {
    if (checkedArithmetic_ && (value < (std::numeric_limits<int>::min)() || value > (std::numeric_limits<int>::max)()))
        throw std::invalid_argument("integer arithmetic overflow");
    return static_cast<int>(value);
}

// ─── Public API ──────────────────────────────────────────────

DiceResult DiceExpression::evaluate(const std::string& input, const DiceExpressionOptions& options) {
    lastExpression_ = input;
    options_ = options;

    // The parser sees the display form with an implicit "1" before a bare 'd'.
    const std::string display = normalizeDisplay(input, options.defaultFaces);

    // Lex (must not throw — return a failure so callers can fall back, e.g. to OneDice)
    try {
        tokens_ = tokenize(preprocessForParse(display));
    } catch (const AppException& e) {
        return DiceResult::failure(input, e.userMessage(), e.errorCodeInt());
    } catch (const std::exception& e) {
        return DiceResult::failure(input, std::string("lex error: ") + e.what(), 2001);
    }
    pos_ = 0;
    nesting_ = 0;

    if (tokens_.empty() || tokens_.back().type == TokenType::EOF_TOKEN && tokens_.size() == 1) {
        return DiceResult::failure(input, "empty expression", 2001);
    }

    // Parse
    std::unique_ptr<ASTNode> ast;
    try {
        ast = parseExpression();
        if (tokens_[pos_].type != TokenType::EOF_TOKEN) {
            // Extra tokens after valid expression
            std::ostringstream oss;
            oss << "unexpected token '" << tokens_[pos_].value << "' after expression";
            return DiceResult::failure(input, oss.str(), 2001);
        }
    } catch (const AppException& e) {
        return DiceResult::failure(input, e.userMessage(), e.errorCodeInt());
    } catch (const std::exception& e) {
        return DiceResult::failure(input, std::string("parse error: ") + e.what(), 2001);
    }

    // Evaluate & render in the original Dice! style:
    //   显示式 [=分项展开] [=各项合计] [=总和]   (collapsing identical stages)
    try {
        std::vector<int> results;

        // Split the top-level additive spine into signed terms.
        std::vector<std::pair<bool, const ASTNode*>> terms;
        flattenAdditive(ast.get(), false, terms);
        const bool multiTerm = terms.size() > 1;

        std::string sep;       // 分项: dice expanded, e.g. "(4+2+6)+2"
        std::string combined;  // 各项: per-term subtotals,  e.g. "12+2"
        std::string evaluatedDisplay;
        int total = 0;

        for (size_t i = 0; i < terms.size(); ++i) {
            const bool neg = terms[i].first;
            const ASTNode* node = terms[i].second;
            // A term's dice get parentheses when the expression has several terms
            // or the term itself is compound (×/÷).
            const bool parenDice = multiTerm || (node->kind == ASTNode::Kind::kBinaryOp);

            RenderResult r = renderEval(node, parenDice, results);
            if (!multiTerm && !neg && !r.displayOverride.empty())
                evaluatedDisplay = r.displayOverride;
            const int signedVal = neg ? checkedValue(-int64_t(r.value)) : r.value;
            total = checkedValue(int64_t(total) + signedVal);

            const std::string sign = (i == 0) ? (neg ? "-" : "") : (neg ? "-" : "+");
            const std::string subtotal = std::to_string(r.value);
            const bool afterSign = i > 0 || neg;
            sep      += sign + (afterSign && leadingMinus(r.sep) ? bracketed(r.sep) : r.sep);
            combined += sign + (afterSign && r.value < 0 ? bracketed(subtotal) : subtotal);
        }

        const std::string totalStr = std::to_string(total);

        // FormCompleteString: chain the stages, dropping any that repeat the previous.
        std::string formatted = evaluatedDisplay.empty() ? display : evaluatedDisplay;
        // Too long to read: like the original, leave out the individual dice.
        if (sep.size() > kMaxExpansion) sep = combined;
        if (formatted != sep)      formatted += "=" + sep;
        if (sep != combined)       formatted += "=" + combined;
        if (combined != totalStr)  formatted += "=" + totalStr;

        return DiceResult::success(input, results, total, false, false,
                                    formatted, formatted);
    } catch (const AppException& e) {
        return DiceResult::failure(input, e.userMessage(), e.errorCodeInt(),
                                   DiceFailureKind::kEvaluation);
    } catch (const std::exception& e) {
        return DiceResult::failure(input, std::string("evaluation error: ") + e.what(), 2001,
                                   DiceFailureKind::kEvaluation);
    }
}

// ─── Faithful formatting helpers ─────────────────────────────

void DiceExpression::flattenAdditive(const ASTNode* node, bool negative,
        std::vector<std::pair<bool, const ASTNode*>>& out) {
    if (node && node->kind == ASTNode::Kind::kBinaryOp &&
        (node->op == '+' || node->op == '-')) {
        flattenAdditive(node->left.get(), negative, out);
        // For '-', the right operand's sign flips.
        flattenAdditive(node->right.get(),
            node->op == '-' ? !negative : negative, out);
    } else {
        out.emplace_back(negative, node);
    }
}

DiceExpression::RenderResult DiceExpression::renderEval(
        const ASTNode* node, bool parenDice, std::vector<int>& results) {
    RenderResult out;
    if (!node) return out;

    switch (node->kind) {
        case ASTNode::Kind::kNumber:
            out.value = node->value;
            out.sep = std::to_string(node->value);
            return out;

        case ASTNode::Kind::kUnaryMinus: {
            // Always bracket a multi-die group so "-3D6" shows "-(1+2+3)", not "-1+2+3".
            RenderResult r = renderEval(node->left.get(), true, results);
            out.value = checkedValue(-int64_t(r.value));
            out.sep = "-" + (r.precedence < kAtom ? bracketed(r.sep) : r.sep);
            out.precedence = kNegation;
            return out;
        }

        case ASTNode::Kind::kBinaryOp: {
            // Nested +/- (inside parens) and ×/÷ both force child dice to parenthesize.
            RenderResult l = renderEval(node->left.get(), true, results);
            RenderResult r = renderEval(node->right.get(), true, results);
            const bool multiplicative = node->op == '*' || node->op == '/';
            out.precedence = multiplicative ? kMultiplicative : kAdditive;
            // The AST has no brackets, so restore the ones its shape implies:
            // (1+2)×3 and 8/(2×2) must not read as 1+2×3 and 8/2×2.  Operators
            // associate left, so the left side needs them only below this level;
            // the right side also needs them at the same level unless regrouping
            // is exact (a+(b-c) = a+b-c, a×(b×c) = a×b×c, but integer a×(b/c)
            // differs from a×b/c).
            const bool rightIsDivision = node->right->kind == ASTNode::Kind::kBinaryOp && node->right->op == '/';
            const bool sameLevelNeedsBrackets = node->op == '-' || node->op == '/' ||
                (node->op == '*' && rightIsDivision);
            const std::string left = l.precedence < out.precedence ? bracketed(l.sep) : l.sep;
            const std::string right = r.precedence < out.precedence || leadingMinus(r.sep) ||
                (r.precedence == out.precedence && sameLevelNeedsBrackets) ? bracketed(r.sep) : r.sep;
            switch (node->op) {
                case '+': out.value = checkedValue(int64_t(l.value) + r.value); out.sep = left + "+" + right; break;
                case '-': out.value = checkedValue(int64_t(l.value) - r.value); out.sep = left + "-" + right; break;
                case '*': out.value = checkedValue(int64_t(l.value) * r.value); out.sep = left + "×" + right; break;
                case '/':
                    if (r.value == 0)
                        throw AppException(ApiErrorCode::kDiceInvalidExpression, "division by zero");
                    out.value = checkedValue(int64_t(l.value) / r.value); out.sep = left + "/" + right; break;
                default:
                    throw AppException(ApiErrorCode::kDiceInvalidExpression,
                        std::string("unknown operator: ") + node->op);
            }
            return out;
        }

        case ASTNode::Kind::kDiceRoll:
            return renderDice(node, nullptr, parenDice, results);
        case ASTNode::Kind::kKeepHighest:
            return renderDice(node->left.get(), node->right.get(), parenDice, results);
        case ASTNode::Kind::kBonusPenalty:
            return renderBonusPenalty(node, results);
        case ASTNode::Kind::kFudge:
            return renderFudge(node, results);
    }
    return out;
}

DiceExpression::RenderResult DiceExpression::renderDice(
        const ASTNode* node, const ASTNode* keep, bool parenDice, std::vector<int>& results) {
    RenderResult out;
    const int count = renderEval(node->left.get(), true, results).value;
    const int sides = renderEval(node->right.get(), true, results).value;
    const int kept = keep ? renderEval(keep, true, results).value : count;
    requireDiceCount(count);
    if (sides < 1)
        throw AppException(ApiErrorCode::kDiceInvalidExpression,
            "dice sides must be >= 1: " + std::to_string(sides));
    if (keep && kept < 1)
        throw AppException(ApiErrorCode::kDiceInvalidExpression,
            "must keep at least 1 die: " + std::to_string(kept));

    // A later, higher die takes the place of the lowest one kept so far.
    std::vector<int> dice;
    for (int i = 0; i < count; ++i) {
        const int roll = randomFn_(sides);
        results.push_back(roll);
        if (dice.size() < static_cast<size_t>(kept)) { dice.push_back(roll); continue; }
        const auto lowest = std::min_element(dice.begin(), dice.end());
        if (roll > *lowest) *lowest = roll;
    }
    if (dice.size() > kSortAbove) std::sort(dice.begin(), dice.end());

    int sum = 0;
    std::string inner;
    for (const int die : dice) {
        sum = checkedValue(int64_t(sum) + die);
        if (!inner.empty()) inner += "+";
        inner += std::to_string(die);
    }
    out.value = sum;
    const auto literal = [](const ASTNode* part) { return part->kind == ASTNode::Kind::kNumber; };
    const bool dynamicDice = !literal(node->left.get()) || !literal(node->right.get()) || (keep && !literal(keep));
    if (dynamicDice)
        out.displayOverride = std::to_string(count) + "D" + std::to_string(sides)
            + (keep ? "K" + std::to_string(kept) : "");
    if (dice.empty()) {
        out.sep = "0";
    } else if (dynamicDice) {
        out.sep = "{" + inner + "}(" + std::to_string(sum) + ")";
    } else {
        out.sep = (dice.size() > 1 && parenDice) ? bracketed(inner) : inner;
        if (dice.size() > 1 && !parenDice) out.precedence = kAdditive;
    }
    return out;
}

DiceExpression::RenderResult DiceExpression::renderBonusPenalty(
        const ASTNode* node, std::vector<int>& results) {
    const bool bonus = node->op == 'b';
    const int count = renderEval(node->left.get(), true, results).value;
    requireDiceCount(count);
    if (count < 1)
        throw AppException(ApiErrorCode::kDiceInvalidExpression,
            "needs at least 1 bonus or penalty die: " + std::to_string(count));

    const int base = randomFn_(100);
    int value = base;
    std::string extras;
    for (int i = 0; i < count; ++i) {
        const int roll = randomFn_(10);
        const int tens = base % 10 == 0 ? roll : roll - 1;
        extras += (i ? " " : "") + std::to_string(tens);
        if (bonus ? tens < value / 10 : tens > value / 10) value = tens * 10 + base % 10;
    }
    results.push_back(value);
    RenderResult out;
    out.value = value;
    out.sep = std::to_string(base) + "[" + (bonus ? options_.bonusLabel : options_.penaltyLabel) + ":" + extras + "]";
    return out;
}

DiceExpression::RenderResult DiceExpression::renderFudge(
        const ASTNode* node, std::vector<int>& results) {
    const int count = renderEval(node->left.get(), true, results).value;
    requireDiceCount(count);
    if (count < 1)
        throw AppException(ApiErrorCode::kDiceInvalidExpression,
            "needs at least 1 fudge die: " + std::to_string(count));
    RenderResult out;
    std::string inner;
    for (int i = 0; i < count; ++i) {
        const int value = randomFn_(3) - 2;
        results.push_back(value);
        out.value += value;
        if (i) inner += " ";
        inner += value > 0 ? "+" : value < 0 ? "-" : "0";
    }
    out.sep = "[" + inner + "]";
    return out;
}

std::string DiceExpression::normalizeDisplay(const std::string& input, int defaultFaces) {
    const auto next = [&](size_t i) {
        while (++i < input.size() && std::isspace(static_cast<unsigned char>(input[i]))) {}
        return i < input.size() ? static_cast<char>(std::toupper(static_cast<unsigned char>(input[i]))) : '\0';
    };
    // A part may be omitted only where the expression ends or an operator follows,
    // so text the parser does not know ("dd6", "4d6kh3") stays unknown to it.
    const auto omitted = [](char ch) { return ch == '\0' || std::string("+-*/X)").find(ch) != std::string::npos; };
    std::string out;
    char previous = '\0';
    bool dieBefore = false;   // the number just read belongs to `XdY`
    for (size_t i = 0; i < input.size(); ++i) {
        const char ch = static_cast<char>(std::toupper(static_cast<unsigned char>(input[i])));
        const bool operandStart = previous == '\0' || std::string("+-*/(").find(previous) != std::string::npos;
        std::string piece(1, input[i]);
        if (ch == 'X') piece = "*";
        else if (ch == 'D') {
            const char after = next(i);
            piece = after == 'F' && operandStart ? "4D" : "D";
            // `4d6d` has no faces to fall back on: the original rejects it.
            if (dieBefore && previous != ')') {}
            else if (omitted(after) || (after == 'K' && !std::isalpha(static_cast<unsigned char>(next(input.find_first_of("kK", i))))))
                piece += std::to_string(defaultFaces);
        } else if (ch == 'K') piece = omitted(next(i)) ? "K1" : "K";
        else if (ch == 'F') piece = operandStart ? "4DF" : previous == 'D' ? "F" : "DF";
        else if (ch == 'B' || ch == 'P') piece = std::string(1, ch);
        if (ch == 'D') dieBefore = true;
        else if (!std::isdigit(static_cast<unsigned char>(ch)) && !std::isspace(static_cast<unsigned char>(ch))) dieBefore = false;
        out += piece;
        if (!std::isspace(static_cast<unsigned char>(piece.back()))) previous = piece.back();
    }
    return out;
}

std::string DiceExpression::preprocessForParse(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 2);
    for (size_t i = 0; i < input.size(); ++i) {
        const char c = input[i];
        if ((c == 'd' || c == 'D')) {
            // Insert implicit "1" if 'd' is at the start or follows an operator/paren.
            const bool bareLeading = out.empty() ||
                out.back() == '+' || out.back() == '-' || out.back() == '*' ||
                out.back() == '/' || out.back() == '(';
            if (bareLeading) out += '1';
        }
        out += c;
    }
    return out;
}

// ─── Lexer ───────────────────────────────────────────────────

std::vector<DiceToken> DiceExpression::tokenize(const std::string& input) {
    std::vector<DiceToken> tokens;
    size_t i = 0;

    while (i < input.size()) {
        char ch = input[i];

        // Skip whitespace
        if (std::isspace(static_cast<unsigned char>(ch))) {
            ++i;
            continue;
        }

        // Number
        if (std::isdigit(static_cast<unsigned char>(ch))) {
            std::string numStr;
            while (i < input.size() && std::isdigit(static_cast<unsigned char>(input[i]))) {
                numStr += input[i];
                ++i;
            }
            int val = std::stoi(numStr);
            tokens.emplace_back(TokenType::NUMBER, numStr, val);
            continue;
        }

        // Dice operator (case-insensitive 'd')
        if (ch == 'd' || ch == 'D') {
            tokens.emplace_back(TokenType::DICE_OP, std::string(1, 'd'));
            ++i;
            continue;
        }

        // Bonus, penalty, keep-highest and fudge operators
        static const std::map<char, TokenType> letters = {{'B', TokenType::BONUS}, {'P', TokenType::PENALTY},
                                                          {'K', TokenType::KEEP}, {'F', TokenType::FUDGE}};
        if (const auto letter = letters.find(ch); letter != letters.end()) {
            tokens.emplace_back(letter->second, std::string(1, ch));
            ++i;
            continue;
        }

        // Single-char operators
        switch (ch) {
            case '+': tokens.emplace_back(TokenType::PLUS, "+");   ++i; break;
            case '-': tokens.emplace_back(TokenType::MINUS, "-");  ++i; break;
            case '*': tokens.emplace_back(TokenType::STAR, "*");   ++i; break;
            case '/': tokens.emplace_back(TokenType::SLASH, "/");  ++i; break;
            case '(': tokens.emplace_back(TokenType::LPAREN, "("); ++i; break;
            case ')': tokens.emplace_back(TokenType::RPAREN, ")"); ++i; break;
            default: {
                // Unknown character
                std::ostringstream oss;
                oss << "unexpected " << unexpectedInputUnit(input, i);
                throw AppException(ApiErrorCode::kDiceInvalidExpression, oss.str());
            }
        }
    }

    tokens.emplace_back(TokenType::EOF_TOKEN, "<EOF>");
    return tokens;
}

// ─── Parser helpers ─────────────────────────────────────────

DiceToken DiceExpression::peek() const {
    if (pos_ < tokens_.size()) return tokens_[pos_];
    return DiceToken(TokenType::EOF_TOKEN, "<EOF>");
}

DiceToken DiceExpression::advance() {
    if (pos_ < tokens_.size()) return tokens_[pos_++];
    return DiceToken(TokenType::EOF_TOKEN, "<EOF>");
}

bool DiceExpression::match(TokenType type) {
    if (peek().type == type) {
        advance();
        return true;
    }
    return false;
}

DiceToken DiceExpression::expect(TokenType type) {
    auto tok = advance();
    if (tok.type != type) {
        std::ostringstream oss;
        oss << "expected " << tokenTypeName(type)
            << " but got " << tokenTypeName(tok.type)
            << " ('" << tok.value << "')";
        throw AppException(ApiErrorCode::kDiceInvalidExpression, oss.str());
    }
    return tok;
}

// ─── Recursive-descent parser ────────────────────────────────
// Expression → Term (('+' | '-') Term)*

std::unique_ptr<ASTNode> DiceExpression::parseExpression() {
    auto left = parseTerm();

    while (true) {
        TokenType t = peek().type;
        if (t == TokenType::PLUS) {
            advance();
            auto right = parseTerm();
            left = ASTNode::makeBinaryOp('+', std::move(left), std::move(right));
        } else if (t == TokenType::MINUS) {
            advance();
            auto right = parseTerm();
            left = ASTNode::makeBinaryOp('-', std::move(left), std::move(right));
        } else {
            break;
        }
    }

    return left;
}

// Term → Factor (('*' | '/') Factor)*

std::unique_ptr<ASTNode> DiceExpression::parseTerm() {
    auto left = parseFactor();

    while (true) {
        TokenType t = peek().type;
        if (t == TokenType::STAR) {
            advance();
            auto right = parseFactor();
            left = ASTNode::makeBinaryOp('*', std::move(left), std::move(right));
        } else if (t == TokenType::SLASH) {
            advance();
            auto right = parseFactor();
            left = ASTNode::makeBinaryOp('/', std::move(left), std::move(right));
        } else {
            break;
        }
    }

    return left;
}

// Factor → NUMBER | '(' Expression ')' | ('+' | '-') Factor | DiceExpr
// DiceExpr → Factor 'd' Factor

std::unique_ptr<ASTNode> DiceExpression::parseFactor() {
    struct Level {
        int& value;
        explicit Level(int& nesting) : value(++nesting) {}
        ~Level() { --value; }
    } level(nesting_);
    if (nesting_ > kMaxDepth) throwTooDeep();

    // Handle unary plus/minus
    if (peek().type == TokenType::PLUS) {
        advance();  // Discard unary plus
        return parseFactor();
    }
    if (peek().type == TokenType::MINUS) {
        advance();
        auto operand = parseFactor();
        return ASTNode::makeUnaryMinus(std::move(operand));
    }

    const auto unexpected = [this] {
        return AppException(ApiErrorCode::kDiceInvalidExpression, "unexpected token '" + peek().value + "'");
    };
    if (peek().type == TokenType::BONUS || peek().type == TokenType::PENALTY) {
        const char op = advance().type == TokenType::BONUS ? 'b' : 'p';
        const bool counted = peek().type == TokenType::NUMBER || peek().type == TokenType::LPAREN;
        auto roll = ASTNode::makeSpecial(ASTNode::Kind::kBonusPenalty, op,
            counted ? parsePrimary() : ASTNode::makeNumber(1));
        if (peek().type == TokenType::DICE_OP) throw unexpected();
        return roll;
    }

    // Dice operators share one precedence level and therefore fold from left
    // to right: 10d10d1 is (10d10)d1, never 10d(10d1).
    auto left = parsePrimary();
    bool rolled = false;
    while (peek().type == TokenType::DICE_OP) {
        advance();
        if (peek().type == TokenType::FUDGE) {
            if (rolled) throw unexpected();
            advance();
            left = ASTNode::makeSpecial(ASTNode::Kind::kFudge, 'f', std::move(left));
            if (peek().type == TokenType::DICE_OP) throw unexpected();
            return left;
        }
        left = ASTNode::makeDiceRoll(std::move(left), parsePrimary());
        rolled = true;
        if (match(TokenType::KEEP)) {
            left = ASTNode::makeSpecial(ASTNode::Kind::kKeepHighest, 'k', std::move(left), parsePrimary());
            if (peek().type == TokenType::DICE_OP) throw unexpected();
            return left;
        }
    }
    return left;
}

std::unique_ptr<ASTNode> DiceExpression::parsePrimary() {
    // Parenthesized expression
    if (peek().type == TokenType::LPAREN) {
        advance();  // '('
        auto expr = parseExpression();
        expect(TokenType::RPAREN);  // ')'
        return expr;
    }

    // Number literal
    if (peek().type == TokenType::NUMBER) {
        auto tok = advance();
        return ASTNode::makeNumber(tok.number);
    }

    // Unexpected token
    auto tok = peek();
    std::ostringstream oss;
    oss << "unexpected token '" << tok.value << "'";
    throw AppException(ApiErrorCode::kDiceInvalidExpression, oss.str());
}

}  // namespace dice
