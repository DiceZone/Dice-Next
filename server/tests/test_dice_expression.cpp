#include "test_framework.h"
#include "../src/core/dice/dice_expression.h"
#include "../src/core/dice/dice_result.h"

#include <vector>

using namespace dice;

TEST(DiceExpression, RepeatedDiceOperatorsAssociateLeftToRight) {
    std::vector<int> requestedSides;
    DiceExpression expression([&](int sides) {
        requestedSides.push_back(sides);
        return sides == 1 ? 1 : 5;
    });

    const DiceResult result = expression.evaluate("10d10d1");

    ASSERT_TRUE(result.ok());
    ASSERT_EQ(result.modifiedTotal, 50);
    ASSERT_TRUE(result.formattedOutput.rfind("50D1={", 0) == 0);
    ASSERT_TRUE(result.formattedOutput.size() >= 8
        && result.formattedOutput.substr(result.formattedOutput.size() - 8) == "}(50)=50");
    // Left association first rolls 10D10 (10 calls), then rolls its result
    // 50D1 (50 calls).  Right association would call D1 first and only make
    // 20 calls in total, despite coincidentally producing the same total.
    ASSERT_EQ((int)requestedSides.size(), 60);
    for (int i = 0; i < 10; ++i) ASSERT_EQ(requestedSides[i], 10);
    for (size_t i = 10; i < requestedSides.size(); ++i) ASSERT_EQ(requestedSides[i], 1);
}

TEST(DiceExpression, ThreeDiceOperatorsFoldInSourceOrder) {
    std::vector<int> requestedSides;
    DiceExpression expression([&](int sides) {
        requestedSides.push_back(sides);
        return 1;
    });

    const DiceResult result = expression.evaluate("2d6d4d1");

    ASSERT_TRUE(result.ok());
    // (2D6)=2, then (2D4)=2, then (2D1)=2.
    ASSERT_EQ(result.modifiedTotal, 2);
    ASSERT_EQ((int)requestedSides.size(), 6);
    ASSERT_EQ(requestedSides[0], 6);
    ASSERT_EQ(requestedSides[1], 6);
    ASSERT_EQ(requestedSides[2], 4);
    ASSERT_EQ(requestedSides[3], 4);
    ASSERT_EQ(requestedSides[4], 1);
    ASSERT_EQ(requestedSides[5], 1);
}

TEST(DiceExpression, ParenthesesCanStillRequestRightAssociationExplicitly) {
    std::vector<int> requestedSides;
    DiceExpression expression([&](int sides) {
        requestedSides.push_back(sides);
        return 1;
    });

    const DiceResult result = expression.evaluate("2d(6d1)");

    ASSERT_TRUE(result.ok());
    // The parenthesized side expression is evaluated first.
    ASSERT_EQ((int)requestedSides.size(), 8);
    for (int i = 0; i < 6; ++i) ASSERT_EQ(requestedSides[i], 1);
    ASSERT_EQ(requestedSides[6], 6);
    ASSERT_EQ(requestedSides[7], 6);
}

namespace {
std::string rendered(const std::string& input, int face = 4) {
    DiceExpression expression([face](int) { return face; });
    const DiceResult result = expression.evaluate(input);
    return result.ok() ? result.formattedOutput : "error: " + result.error;
}
}  // namespace

TEST(DiceExpression, NegativeOperandsKeepTheirBrackets) {
    // .r 5-(-1) once showed "5-(-1)=5--1=6".
    ASSERT_EQ(rendered("5-(-1)"), std::string("5-(-1)=6"));
    ASSERT_EQ(rendered("5+(-1)"), std::string("5+(-1)=4"));
    ASSERT_EQ(rendered("-(-1)"), std::string("-(-1)=1"));
    ASSERT_EQ(rendered("3*-1"), std::string("3*-1=3×(-1)=-3"));
    ASSERT_EQ(rendered("10/-2"), std::string("10/-2=10/(-2)=-5"));
    ASSERT_EQ(rendered("1d6-(-1d4)"), std::string("1D6-(-1D4)=4-(-4)=8"));
    ASSERT_EQ(rendered("5-(-1)*2"), std::string("5-(-1)*2=5-(-1×2)=5-(-2)=7"));
}

TEST(DiceExpression, ExpandedFormulaKeepsGroupingOfTheInput) {
    // Each expanded stage must read as the value it leads to.
    ASSERT_EQ(rendered("(1+2)*3"), std::string("(1+2)*3=(1+2)×3=9"));
    ASSERT_EQ(rendered("(1-5)*2"), std::string("(1-5)*2=(1-5)×2=-8"));
    ASSERT_EQ(rendered("8/(2*2)"), std::string("8/(2*2)=8/(2×2)=2"));
    // Integer division: 3×(5/2) = 6 but 3×5/2 = 7.
    ASSERT_EQ(rendered("3*(5/2)"), std::string("3*(5/2)=3×(5/2)=6"));
    ASSERT_EQ(rendered("-(1+2)"), std::string("-(1+2)=-3"));
    ASSERT_EQ(rendered("-(2*3)"), std::string("-(2*3)=-(2×3)=-6"));
    ASSERT_EQ(rendered("-3d6"), std::string("-3D6=-(4+4+4)=-12"));
    ASSERT_EQ(rendered("2*(1d6+1)"), std::string("2*(1D6+1)=2×(4+1)=10"));
    ASSERT_EQ(rendered("(2d10+5)*2"), std::string("(2D10+5)*2=((4+4)+5)×2=26"));
    ASSERT_EQ(rendered("-(1d6+1)*2"), std::string("-(1D6+1)*2=-(4+1)×2=-10"));
}

TEST(DiceExpression, ExactRegroupingStaysFlat) {
    ASSERT_EQ(rendered("3d6+2"), std::string("3D6+2=(4+4+4)+2=12+2=14"));
    ASSERT_EQ(rendered("10-(2+3)"), std::string("10-(2+3)=10-2-3=5"));
    ASSERT_EQ(rendered("10-(2-3)"), std::string("10-(2-3)=10-2+3=11"));
    ASSERT_EQ(rendered("1-(2*3)"), std::string("1-(2*3)=1-2×3=1-6=-5"));
    ASSERT_EQ(rendered("2*(3*4)"), std::string("2*(3*4)=2×3×4=24"));
    ASSERT_EQ(rendered("8/2*2"), std::string("8/2*2=8/2×2=8"));
    ASSERT_EQ(rendered("3d6"), std::string("3D6=4+4+4=12"));
}

TEST(DiceExpressionRendering, ZeroDiceShowsZero) {
    ASSERT_EQ(rendered("0d6"), std::string("0D6=0"));
    ASSERT_EQ(rendered("0d6+3"), std::string("0D6+3=0+3=3"));
    ASSERT_EQ(rendered("(1-1)d6"), std::string("0D6=0"));
}

// Every expected text below is what the original Dice! (RD.cpp) prints for the
// same rolls, except that `*` is kept where the original prints `X`.
TEST(DiceExpressionLegacy, FormsOfTheOriginalDice) {
    const auto run = [](const std::string& input, std::vector<int> rolls) {
        size_t next = 0;
        DiceExpression expression([&](int) { return rolls[next++ % rolls.size()]; });
        const DiceResult result = expression.evaluate(input);
        return result.ok() ? result.formattedOutput : "error: " + result.error;
    };
    // keep highest: a later die replaces the lowest one kept so far
    ASSERT_EQ(run("4d6k3", {2, 2, 3, 3}), std::string("4D6K3=3+2+3=8"));
    ASSERT_EQ(run("4d6k", {2, 2, 3, 3}), std::string("4D6K1=3"));
    ASSERT_EQ(run("2d20k1+5", {12, 10}), std::string("2D20K1+5=12+5=17"));
    ASSERT_EQ(run("4d6k3x2", {2, 2, 3, 3}), std::string("4D6K3*2=(3+2+3)×2=16"));
    ASSERT_EQ(run("4d6k9", {2, 2, 3, 3}), std::string("4D6K9=2+2+3+3=10"));
    // bonus and penalty dice; a base ending in 0 uses tens 1..10
    ASSERT_EQ(run("b2", {92, 10, 3}), std::string("B2=92[奖励骰:9 2]=22"));
    ASSERT_EQ(run("p", {35, 6}), std::string("P=35[惩罚骰:5]=55"));
    ASSERT_EQ(run("b+5", {92, 10}), std::string("B+5=92[奖励骰:9]+5=92+5=97"));
    ASSERT_EQ(run("p", {50, 10}), std::string("P=50[惩罚骰:10]=100"));
    // fudge dice
    ASSERT_EQ(run("4df", {2, 2, 3, 3}), std::string("4DF=[0 0 + +]=2"));
    ASSERT_EQ(run("df+3", {2, 2, 3, 3}), std::string("4DF+3=[0 0 + +]+3=2+3=5"));
    ASSERT_EQ(run("2f", {1, 2}), std::string("2DF=[- 0]=-1"));
    // omitted faces and x
    ASSERT_EQ(run("2d+3", {40, 2}), std::string("2D100+3=(40+2)+3=42+3=45"));
    ASSERT_EQ(run("2d-3", {40, 2}), std::string("2D100-3=(40+2)-3=42-3=39"));
    ASSERT_EQ(run("1d6+d+5", {4, 55}), std::string("1D6+D100+5=4+55+5=64"));
    ASSERT_EQ(run("d*2", {10}), std::string("D100*2=10×2=20"));
    ASSERT_EQ(run("3d6x2", {1, 2, 3}), std::string("3D6*2=(1+2+3)×2=12"));
}

TEST(DiceExpressionLegacy, UnknownFormsAreLeftToTheNextEngine) {
    for (const auto* input : {"4d6kh3", "4d6kl1", "4d6q1", "4d6d", "4d6d+1", "dkh", "dd6", "2dd6", "b2d6", "2b", "1d6f", "4d6k3d2", "k", "3d6x", "bf", "10a10"}) {
        int rolls = 0;
        DiceExpression expression([&](int) { ++rolls; return 1; });
        const auto result = expression.evaluate(input);
        ASSERT_FALSE(result.ok());
        ASSERT_TRUE(result.failureKind == DiceFailureKind::kUnsupportedSyntax);
        ASSERT_EQ(rolls, 0);
    }
    for (const auto* input : {"4d6k0", "b0", "0df", "1001d6k3"}) {
        DiceExpression expression([](int) { return 1; });
        const auto result = expression.evaluate(input);
        ASSERT_FALSE(result.ok());
        ASSERT_TRUE(result.failureKind == DiceFailureKind::kEvaluation);
    }
}

TEST(DiceExpressionLegacy, LargeRollsAreSortedAndLongExpansionsLeftOut) {
    int next = 0;
    DiceExpression expression([&](int faces) { return next++ % faces + 1; });
    ASSERT_EQ(expression.evaluate("21d3").formattedOutput,
        std::string("21D3=1+1+1+1+1+1+1+2+2+2+2+2+2+2+3+3+3+3+3+3+3=42"));
    ASSERT_EQ(expression.evaluate("999d3+1").formattedOutput, std::string("999D3+1=1998+1=1999"));
}

TEST(DiceExpressionLegacy, DefaultFacesAndLabelsComeFromTheCaller) {
    std::vector<int> faces;
    DiceExpression expression([&](int sides) { faces.push_back(sides); return 1; });
    DiceExpressionOptions options;
    options.defaultFaces = 20;
    options.bonusLabel = "bonus";
    ASSERT_EQ(expression.evaluate("d+2", options).formattedOutput, std::string("D20+2=1+2=3"));
    ASSERT_TRUE(faces == std::vector<int>{20});
    ASSERT_EQ(expression.evaluate("b", options).formattedOutput, std::string("B=1[bonus:0]=1"));
}
