#include "test_framework.h"
#include <string>
#include <utility>
#include "../src/core/dice/dice_expression.h"
#include "../src/core/dice/dice_result.h"

#include <onedice/onedice.h>
#include <dicescript/dicescript.h>

using namespace dice;

TEST(ExpressionFallback, NativeUnsupportedSyntaxDoesNotConsumeRandomness) {
    int rolls = 0;
    DiceExpression expression([&](int) { ++rolls; return 3; });

    const DiceResult result = expression.evaluate("1d6kh1");

    ASSERT_FALSE(result.ok());
    ASSERT_TRUE(result.failureKind == DiceFailureKind::kUnsupportedSyntax);
    ASSERT_EQ(rolls, 0);
}

TEST(ExpressionFallback, NativeEvaluationFailureIsNotFallbackEligible) {
    int rolls = 0;
    DiceExpression expression([&](int) { ++rolls; return 3; });

    const DiceResult result = expression.evaluate("1d6/0");

    ASSERT_FALSE(result.ok());
    ASSERT_TRUE(result.failureKind == DiceFailureKind::kEvaluation);
    ASSERT_EQ(rolls, 1);
}

TEST(ExpressionFallback, OneDiceClassifiesUnsupportedSyntax) {
    const auto result = onedice::eval("1d6unknown", 100, [](long long) { return 1LL; });

    ASSERT_FALSE(result.ok);
    ASSERT_TRUE(result.errorKind == onedice::ErrorKind::UnsupportedSyntax);
}

TEST(ExpressionFallback, OneDiceClassifiesEvaluationFailure) {
    const auto result = onedice::eval("1d6/0", 100, [](long long) { return 1LL; });

    ASSERT_FALSE(result.ok);
    ASSERT_TRUE(result.errorKind == onedice::ErrorKind::Evaluation);
}

TEST(ExpressionFallback, OneDiceRequiresFullExpressionConsumption) {
    const auto result = onedice::eval("1d6+2)", 100, [](long long) { return 1LL; });

    ASSERT_FALSE(result.ok);
    ASSERT_TRUE(result.errorKind == onedice::ErrorKind::UnsupportedSyntax);
}

TEST(ExpressionFallback, OneDiceProbeDoesNotUseExternalRandomState) {
    int rolls = 0;
    const auto probe = onedice::eval("4d6kh3", 100, [](long long) { return 1LL; });
    const auto actual = onedice::eval("4d6kh3", 100, [&](long long) { ++rolls; return 2LL; });

    ASSERT_TRUE(probe.ok);
    ASSERT_TRUE(actual.ok);
    ASSERT_EQ(rolls, 4);
}

TEST(ExpressionFallback, OneDiceProbeEvaluationCanDependOnRandomOutcome) {
    const auto probe = onedice::eval(
        "4d6kh3/(1d2-1)", 100, [](long long) { return 1LL; });

    ASSERT_FALSE(probe.ok);
    ASSERT_TRUE(probe.errorKind == onedice::ErrorKind::Evaluation);

    const auto actual = onedice::eval(
        "4d6kh3/(1d2-1)", 100, [](long long faces) { return faces; });
    ASSERT_TRUE(actual.ok);
    ASSERT_EQ(actual.value, 18);
}

static uint64_t diceScriptMax(void* userdata, uint64_t upperBound) {
    auto* calls = static_cast<uint32_t*>(userdata);
    if (calls != nullptr) ++*calls;
    return upperBound - 1;
}

TEST(ExpressionFallback, DiceScriptValidationDoesNotConsumeRandomness) {
    dicescript_options options{};
    dicescript_result result{};
    uint32_t calls = 0;

    dicescript_default_options(&options);
    options.random = diceScriptMax;
    options.random_userdata = &calls;

    ASSERT_TRUE(dicescript_validate("10d10d1", &result));
    ASSERT_EQ(calls, 0u);

    ASSERT_TRUE(dicescript_eval("10d10d1", &options, &result));
    ASSERT_TRUE(result.is_integer);
    ASSERT_EQ(result.integer, 100);
    ASSERT_EQ(calls, 110u);
}

TEST(ExpressionFallback, DiceScriptKeepsEvaluationFailuresTerminal) {
    dicescript_options options{};
    dicescript_result result{};
    dicescript_default_options(&options);
    options.random = diceScriptMax;

    ASSERT_FALSE(dicescript_eval("1d6/0", &options, &result));
    ASSERT_TRUE(result.error_kind == DICESCRIPT_ERROR_EVALUATION);
}

TEST(ExpressionFallback, FullDiceScriptVmValidationDoesNotRoll) {
    dicescript_runtime_options options{};
    dicescript_script_result result{};
    uint32_t calls = 0;
    dicescript_default_runtime_options(&options);
    options.dice.random = diceScriptMax;
    options.dice.random_userdata = &calls;
    auto* context = dicescript_context_create(&options);
    ASSERT_TRUE(context != nullptr);

    ASSERT_TRUE(dicescript_context_validate_expression(
        context, "[1, 2, 3].sum() + 2d6", &result));
    ASSERT_EQ(calls, 0u);
    ASSERT_EQ(result.dice_rolls, 0u);

    ASSERT_TRUE(dicescript_context_eval(
        context, "[1, 2, 3].sum() + 2d6", &result));
    ASSERT_EQ(result.integer, 18);
    ASSERT_EQ(calls, 2u);
    ASSERT_EQ(result.dice_rolls, 2u);
    ASSERT_EQ(result.sample_count, 2u);
    ASSERT_TRUE(dicescript_context_validate_expression_prefix(
        context, "[1, 2, 3].sum() + 2d6 attack", &result));
    ASSERT_TRUE(std::string(result.matched) == "[1, 2, 3].sum() + 2d6");
    ASSERT_TRUE(std::string(result.rest) == " attack");
    ASSERT_EQ(calls, 2u);
    ASSERT_EQ(result.dice_rolls, 0u);

    ASSERT_FALSE(dicescript_context_validate_expression(
        context, "a=1; a+1", &result));
    ASSERT_TRUE(result.error_kind == DICESCRIPT_ERROR_UNSUPPORTED_SYNTAX);
    ASSERT_EQ(calls, 2u);
    dicescript_context_destroy(context);
}

TEST(ExpressionFallback, OneDiceDropsTheRequestedDice) {
    const auto roll = [](const std::string& expression) {
        int next = 0;
        const int faces[] = {5, 1, 6, 3};
        return onedice::eval(expression, 100, [&](long long) { return static_cast<long long>(faces[next++ % 4]); });
    };
    const std::pair<const char*, long long> cases[] = {
        {"4d6dl1", 14}, {"4d6dl", 14}, {"4d6dl2", 11}, {"4d6dl3", 6}, {"4d6dl4", 15}, {"4d6dl9", 15},
        {"4d6dh1", 9}, {"4d6dh", 9}, {"4d6dh3", 1}, {"4d6dl1dh1", 8}, {"4d6dl1+1", 15},
        {"4d6kh3", 14}, {"4d6kl1", 1}, {"4d6k3", 14},
    };
    for (const auto& [expression, expected] : cases) {
        const auto result = roll(expression);
        ASSERT_TRUE(result.ok);
        ASSERT_EQ(result.value, expected);
    }
    const auto invalid = roll("4d6dl0");
    ASSERT_FALSE(invalid.ok);
    ASSERT_TRUE(invalid.errorKind == onedice::ErrorKind::Evaluation);
}

TEST(ExpressionFallback, DiceScriptKeepsDiceInsideACommandContext) {
    dicescript_runtime_options options{};
    dicescript_default_runtime_options(&options);
    int next = 0;
    options.dice.random_userdata = &next;
    options.dice.random = [](void* data, uint64_t) -> uint64_t {
        const uint64_t faces[] = {4, 0, 5, 2};
        return faces[(*static_cast<int*>(data))++ % 4];
    };
    const std::pair<const char*, const char*> cases[] = {
        {"4d6kh3", "14"}, {"4d6kl1", "1"}, {"4d6kh", "6"}, {"4d6kh3+1", "15"}, {"4d(6)kh3", "14"},
        {"4d6k3", "14"}, {"4d6dl1", "14"}, {"[5,1,6]kh2", "11"}, {"[5,1,6]kl", "1"},
    };
    for (const auto& [expression, expected] : cases) {
        next = 0;
        dicescript_context* context = dicescript_context_create(&options);
        ASSERT_TRUE(context != nullptr);
        dicescript_script_result result{};
        const bool ok = dicescript_context_eval(context, expression, &result);
        const std::string text = result.text;
        dicescript_context_destroy(context);
        ASSERT_TRUE(ok);
        ASSERT_EQ(text, std::string(expected));
    }
}
