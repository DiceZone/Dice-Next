#include "test_framework.h"
#include "../src/adapter/adapter_interface.h"
#include "../src/core/dice/dice_expression.h"
#include "../src/core/dice/dice_result.h"
#include "../src/core/dice/roll_command_parser.h"
#include "../src/core/plugin_command_priority.h"
#include <onedice/onedice.h>

using namespace dice;

TEST(RollCommandParser, EscapedParenthesesRemainLiteralReasonNotValidArithmetic) {
    const std::string input = R"(5-\(-1\))";
    const auto parsed = roll_command::parse(input, false);
    ASSERT_TRUE(parsed.expression.empty());
    ASSERT_EQ(parsed.reason, input);
    const auto arithmetic = roll_command::parse("5-(-1)", false);
    ASSERT_EQ(arithmetic.expression, std::string("5-(-1)"));
    ASSERT_TRUE(arithmetic.reason.empty());
    DiceExpression native([](int) { return 1; });
    ASSERT_EQ(native.evaluate(arithmetic.expression).modifiedTotal, 6);
}

TEST(RollCommandParser, CompactDefaultDieKeepsSimplifiedChineseReason) {
    const auto parsed = roll_command::parse("d测试");
    ASSERT_TRUE(parsed.expression.empty());
    ASSERT_EQ(parsed.reason, std::string("测试"));
}

TEST(RollCommandParser, CompactDefaultDieKeepsTraditionalChineseReason) {
    const auto parsed = roll_command::parse("D測試");
    ASSERT_TRUE(parsed.expression.empty());
    ASSERT_EQ(parsed.reason, std::string("測試"));
}

TEST(RollCommandParser, CompactReasonDefaultWorksWithEveryExpressionEngine) {
    const auto parsed = roll_command::parse("d测试");
    const std::string expressionText =
        parsed.expression.empty() ? std::string("d100") : parsed.expression;

    DiceExpression native([](int) { return 1; });
    ASSERT_TRUE(native.evaluate(expressionText).ok());

    const auto compatible = onedice::eval(
        expressionText, 100, [](long long) { return 1LL; });
    ASSERT_TRUE(compatible.ok);

    dicescript_options options{};
    dicescript_result enhanced{};
    dicescript_default_options(&options);
    ASSERT_TRUE(dicescript_eval(expressionText.c_str(), &options, &enhanced));
}

TEST(RollCommandParser, UnicodeDiceModifiersRemainExpressions) {
    auto parsed = roll_command::parse("d优势测试");
    ASSERT_EQ(parsed.expression, std::string("d优势"));
    ASSERT_EQ(parsed.reason, std::string("测试"));

    parsed = roll_command::parse("d劣勢檢定");
    ASSERT_EQ(parsed.expression, std::string("d劣勢"));
    ASSERT_EQ(parsed.reason, std::string("檢定"));

    parsed = roll_command::parse("d＋2测试");
    ASSERT_EQ(parsed.expression, std::string("d＋2"));
    ASSERT_EQ(parsed.reason, std::string("测试"));
}

TEST(RollCommandParser, EnhancedDiceScriptPrefixesRemainIntact) {
    auto parsed = roll_command::parse("[1, 2, 3].sum() + 2d6 attack");
    ASSERT_EQ(parsed.expression, std::string("[1, 2, 3].sum() + 2d6"));
    ASSERT_EQ(parsed.reason, std::string("attack"));

    parsed = roll_command::parse("力量+1 检定");
    ASSERT_EQ(parsed.expression, std::string("力量+1"));
    ASSERT_EQ(parsed.reason, std::string("检定"));
}

TEST(RollCommandParser, MultiRollPrefixKeepsFollowingDiceExpression) {
    auto parsed = roll_command::parse("2#d100");
    ASSERT_EQ(parsed.expression, std::string("2#d100"));
    ASSERT_TRUE(parsed.reason.empty());

    parsed = roll_command::parse("12#d6 attack");
    ASSERT_EQ(parsed.expression, std::string("12#d6"));
    ASSERT_EQ(parsed.reason, std::string("attack"));

    parsed = roll_command::parse("2# d100测试");
    ASSERT_EQ(parsed.expression, std::string("2#d100"));
    ASSERT_EQ(parsed.reason, std::string("测试"));
}
TEST(RollCommandParser, PoolCommandsKeepCompactAndSpacedReasons) {
    auto parsed = roll_command::parsePoolInput("5c10测试");
    ASSERT_EQ(parsed.expression, std::string("5c10"));
    ASSERT_EQ(parsed.reason, std::string("测试"));

    parsed = roll_command::parsePoolInput("5c10 测试");
    ASSERT_EQ(parsed.expression, std::string("5c10"));
    ASSERT_EQ(parsed.reason, std::string("测试"));

    parsed = roll_command::parsePoolInput("10a8c7+2 attack");
    ASSERT_EQ(parsed.expression, std::string("10a8c7+2"));
    ASSERT_EQ(parsed.reason, std::string("attack"));

    parsed = roll_command::parsePoolInput("10a8k7 attack");
    ASSERT_EQ(parsed.expression, "10a8k7");
    ASSERT_EQ(parsed.reason, "attack");
    parsed = roll_command::parsePoolInput("10 attack");
    ASSERT_EQ(parsed.expression, std::string("10"));
    ASSERT_EQ(parsed.reason, std::string("attack"));

    parsed = roll_command::parsePoolInput("10 8 reason");
    ASSERT_EQ(parsed.expression, std::string("10 8"));
    ASSERT_EQ(parsed.reason, std::string("reason"));

    parsed = roll_command::parsePoolInput("10测试");
    ASSERT_EQ(parsed.expression, std::string("10"));
    ASSERT_EQ(parsed.reason, std::string("测试"));

    parsed = roll_command::parsePoolInput("5c10+3测试", true);
    ASSERT_EQ(parsed.expression, std::string("5c10+3"));
    ASSERT_EQ(parsed.reason, std::string("测试"));

    parsed = roll_command::parsePoolInput("7c7 - 10 reason", true);
    ASSERT_EQ(parsed.expression, std::string("7c7-10"));
    ASSERT_EQ(parsed.reason, std::string("reason"));

    // Negative arithmetic is opt-in for Double Cross. `.ww` keeps its existing
    // parser semantics and treats this suffix as a reason.
    parsed = roll_command::parsePoolInput("5c10-3测试");
    ASSERT_EQ(parsed.expression, std::string("5c10"));
    ASSERT_EQ(parsed.reason, std::string("-3测试"));
}

TEST(RollCommandParser, DoubleCrossFixedModifierIsStrictAndFinal) {
    auto spec = roll_command::parseDoubleCrossSpec("5c10+3");
    ASSERT_TRUE(spec.valid);
    ASSERT_EQ(spec.pool, 5);
    ASSERT_EQ(spec.critical, 10);
    ASSERT_TRUE(spec.hasModifier);
    ASSERT_EQ(spec.modifier, 3);

    spec = roll_command::parseDoubleCrossSpec("7c7-10");
    ASSERT_TRUE(spec.valid);
    ASSERT_EQ(spec.pool, 7);
    ASSERT_EQ(spec.critical, 7);
    ASSERT_TRUE(spec.hasModifier);
    ASSERT_EQ(spec.modifier, -10);

    spec = roll_command::parseDoubleCrossSpec("5 8+0");
    ASSERT_TRUE(spec.valid);
    ASSERT_EQ(spec.pool, 5);
    ASSERT_EQ(spec.critical, 8);
    ASSERT_TRUE(spec.hasModifier);
    ASSERT_EQ(spec.modifier, 0);

    ASSERT_FALSE(roll_command::parseDoubleCrossSpec("5c10+3+4").valid);
    ASSERT_FALSE(roll_command::parseDoubleCrossSpec("5c10-3oops").valid);
    ASSERT_FALSE(roll_command::parseDoubleCrossSpec("5c10c8+3").valid);
}

TEST(RollCommandParser, CompactDefaultDieKeepsAsciiReason) {
    auto parsed = roll_command::parse("dtest", true);
    ASSERT_TRUE(parsed.expression.empty());
    ASSERT_EQ(parsed.reason, std::string("test"));

    // A spaced expression remains available to DiceScript as an identifier;
    // only the compact `.rdtest` spelling receives legacy reason semantics.
    parsed = roll_command::parse("dtest", false);
    ASSERT_EQ(parsed.expression, std::string("dtest"));
    ASSERT_TRUE(parsed.reason.empty());
}

TEST(RollCommandParser, DiceScriptResultsMustBeNumeric) {
    ASSERT_TRUE(roll_command::isNumericResult(DICESCRIPT_VALUE_INT));
    ASSERT_TRUE(roll_command::isNumericResult(DICESCRIPT_VALUE_FLOAT));
    ASSERT_FALSE(roll_command::isNumericResult(DICESCRIPT_VALUE_NULL));
    ASSERT_FALSE(roll_command::isNumericResult(DICESCRIPT_VALUE_STRING));
    ASSERT_FALSE(roll_command::isNumericResult(DICESCRIPT_VALUE_ARRAY));
}

TEST(RollCommandParser, CompositeDiceScriptDetailIncludesFinalTotal) {
    ASSERT_EQ(roll_command::renderNumericDetail("2", "2[2d1=1+1]"),
              std::string("2[2d1=1+1]"));
    ASSERT_EQ(roll_command::renderNumericDetail("5", "2[2d1=1+1]+3"),
              std::string("2[2d1=1+1]+3=5"));
    ASSERT_EQ(roll_command::renderNumericDetail("3", ""),
              std::string("3"));
}

TEST(PluginCommandPriority, ExactCoreNamesStayReservedButLongerPluginWordsDoNot) {
    ASSERT_TRUE(plugin_command_priority::isReservedCoreCommand("ra"));
    ASSERT_TRUE(plugin_command_priority::isReservedCoreCommand("rah"));
    ASSERT_TRUE(plugin_command_priority::isReservedCoreCommand("drawh"));
    ASSERT_TRUE(plugin_command_priority::isReservedCoreCommand("mrrp"));
    ASSERT_TRUE(plugin_command_priority::isReservedCoreCommand("blackgroup"));
    ASSERT_TRUE(plugin_command_priority::isReservedCoreCommand("死亡豁免"));
    ASSERT_TRUE(plugin_command_priority::isReservedCoreCommand("AI"));
    ASSERT_TRUE(plugin_command_priority::isReservedCoreCommand("game")
                && plugin_command_priority::isReservedCoreCommand("coc6s")
                && plugin_command_priority::isReservedCoreCommand("coc7ds"));
    ASSERT_FALSE(plugin_command_priority::isReservedCoreCommand("ram"));
    ASSERT_FALSE(plugin_command_priority::isReservedCoreCommand("gameHelper"));
    ASSERT_FALSE(plugin_command_priority::isReservedCoreCommand("strike"));
}

TEST(RollCommandParser, NativeLexerReturnsValidUtf8ForUnicodeError) {
    DiceExpression expression([](int) { return 1; });
    const DiceResult result = expression.evaluate("d测试");
    ASSERT_FALSE(result.ok());
    ASSERT_TRUE(result.error.find("测") != std::string::npos);
    ASSERT_TRUE(json(result.error).dump().find("unexpected") != std::string::npos);
}

TEST(RollCommandParser, AdapterJsonBoundaryReplacesMalformedUtf8) {
    std::string malformed = "reply:";
    malformed.push_back(static_cast<char>(0xe6));
    const std::string encoded = dumpJsonUtf8Safe(json{{"content", malformed}});
    const json decoded = json::parse(encoded);
    ASSERT_TRUE(decoded.at("content").get<std::string>().find("reply:") == 0);
    ASSERT_TRUE(encoded.find("\xef\xbf\xbd") != std::string::npos);
}
TEST(MessageFormat, ScopedProfileMayOverrideGlobalTraditional) {
    ASSERT_FALSE(IAdapter::resolveCardMessageMode(false, -1));
    ASSERT_FALSE(IAdapter::resolveCardMessageMode(false, 0));
    ASSERT_TRUE(IAdapter::resolveCardMessageMode(false, 1));
}

// Chat text reaches these parsers unfiltered; a deeply nested one must be refused, not overflow the stack.
TEST(RollCommandParser, DeepNestingIsRefusedByEveryEngine) {
    const auto repeat = [](const std::string& part, int count) {
        std::string out;
        for (int i = 0; i < count; ++i) out += part;
        return out;
    };
    const std::vector<std::string> inputs = {
        repeat("(", 5000), repeat("(", 5000) + "1" + repeat(")", 5000), repeat("-", 5000) + "1", repeat("+", 5000) + "1",
        repeat("1*", 5000) + "1", repeat("1+", 5000) + "1", "1" + repeat("d1", 5000), repeat("1d(", 5000) + "1" + repeat(")", 5000),
        repeat("[", 5000), repeat("x=", 5000) + "1", repeat("1?", 5000) + "1", "x" + repeat(".a", 5000), repeat("1\n", 5000),
    };
    for (const auto& input : inputs) {
        DiceExpression expression([](int) { return 1; });
        ASSERT_FALSE(expression.evaluate(input).ok());
        (void)onedice::eval(input, 100);
        (void)roll_command::parse(input, false);
        dicescript_runtime_options options{};
        dicescript_default_runtime_options(&options);
        std::unique_ptr<dicescript_context, decltype(&dicescript_context_destroy)> context(
            dicescript_context_create(&options), &dicescript_context_destroy);
        const auto result = std::make_unique<dicescript_script_result>();
        dicescript_context_run(context.get(), input.c_str(), result.get());
        ASSERT_FALSE(result->ok != 0);
    }
    DiceExpression expression([](int) { return 1; });
    ASSERT_EQ(expression.evaluate(repeat("(", 60) + "1" + repeat(")", 60)).modifiedTotal, 1);
    ASSERT_EQ(expression.evaluate(repeat("1+", 99) + "1").modifiedTotal, 100);
}

TEST(MessageFormat, ScopedProfileMayOverrideGlobalRich) {
    ASSERT_TRUE(IAdapter::resolveCardMessageMode(true, -1));
    ASSERT_FALSE(IAdapter::resolveCardMessageMode(true, 0));
    ASSERT_TRUE(IAdapter::resolveCardMessageMode(true, 1));
}

TEST(RollCommandParser, LetterXMultipliesOnlyBetweenOperands) {
    const auto check = [](const char* input, const char* expression, const char* reason) {
        const auto parsed = roll_command::parse(input, false);
        ASSERT_EQ(parsed.expression, std::string(expression));
        ASSERT_EQ(parsed.reason, std::string(reason));
    };
    check("3d6x2", "3d6*2", "");
    check("3d6X2+1 x3", "3d6*2+1", "x3");
    check("4d6k3x2 伤害", "4d6k3*2", "伤害");
    check("2x3d6", "2*3d6", "");
    check("3#3d6x2", "3#3d6*2", "");
    check("1d6 x2", "1d6", "x2");
    check("1d6xyz", "1d6", "xyz");
}
