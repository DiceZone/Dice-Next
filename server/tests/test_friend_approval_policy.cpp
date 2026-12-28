#include "test_framework.h"
#include "src/core/friend_approval_policy.h"

using dice::FriendRequestDecision;
using dice::evaluateFriendRequest;

TEST(FriendApproval, LegacyHookCannotGrantApprovalBeyondHostPolicy) {
    using dice::legacyRequestAction;
    using A = dice::LegacyRequestAction;
    ASSERT_TRUE(legacyRequestAction(false, std::nullopt) == A::kContinueHost);
    ASSERT_TRUE(legacyRequestAction(true, std::nullopt) == A::kLeavePending);
    for (const bool blocked : {false, true}) {
        ASSERT_TRUE(legacyRequestAction(blocked, true) == A::kApprove);
        ASSERT_TRUE(legacyRequestAction(blocked, false) == A::kReject);
    }
}

TEST(FriendApproval, HandlesAllPolicies) {
    ASSERT_TRUE(evaluateFriendRequest("manual", "", "", true) == FriendRequestDecision::kPending);
    ASSERT_TRUE(evaluateFriendRequest("all", "", "", false) == FriendRequestDecision::kApprove);
    ASSERT_TRUE(evaluateFriendRequest("reject", "", "", true) == FriendRequestDecision::kReject);

    ASSERT_TRUE(evaluateFriendRequest("keyword", "hello dice", "dice", false) == FriendRequestDecision::kApprove);
    ASSERT_TRUE(evaluateFriendRequest("keyword", "hello", "dice", true) == FriendRequestDecision::kPending);
    ASSERT_TRUE(evaluateFriendRequest("keyword", "hello", "", true) == FriendRequestDecision::kPending);

    ASSERT_TRUE(evaluateFriendRequest("group_used", "", "", true) == FriendRequestDecision::kApprove);
    ASSERT_TRUE(evaluateFriendRequest("group_used", "", "", false) == FriendRequestDecision::kPending);

    ASSERT_TRUE(evaluateFriendRequest("whitelist", "", "", false, true, false) == FriendRequestDecision::kApprove);
    ASSERT_TRUE(evaluateFriendRequest("whitelist", "", "", true, false, false) == FriendRequestDecision::kPending);
    ASSERT_TRUE(evaluateFriendRequest("nonblacklist", "", "", false, false, false) == FriendRequestDecision::kApprove);
    ASSERT_TRUE(evaluateFriendRequest("nonblacklist", "", "", true, true, true) == FriendRequestDecision::kPending);
}
