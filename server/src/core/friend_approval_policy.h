#pragma once

#include <string>
#include <optional>

namespace dice {

enum class FriendRequestDecision { kPending, kApprove, kReject };
enum class LegacyRequestAction { kContinueHost, kLeavePending, kReject, kApprove };
// Shared by friend/group hooks, as in the original Dice!: an explicit approval
// decides the application; `blocked` alone leaves it for the owner.
inline LegacyRequestAction legacyRequestAction(bool blocked, std::optional<bool> approval) {
    if (approval) return *approval ? LegacyRequestAction::kApprove : LegacyRequestAction::kReject;
    return blocked ? LegacyRequestAction::kLeavePending : LegacyRequestAction::kContinueHost;
}

inline FriendRequestDecision evaluateFriendRequest(
        const std::string& policy,
        const std::string& comment,
        const std::string& keyword,
        bool hasGroupCommandHistory,
        bool isWhitelisted = false,
        bool isBlacklisted = false) {
    if (policy == "all") return FriendRequestDecision::kApprove;
    if (policy == "keyword") {
        return !keyword.empty() && comment.find(keyword) != std::string::npos
            ? FriendRequestDecision::kApprove : FriendRequestDecision::kPending;
    }
    if (policy == "group_used") {
        return hasGroupCommandHistory
            ? FriendRequestDecision::kApprove : FriendRequestDecision::kPending;
    }
    if (policy == "whitelist") {
        return isWhitelisted ? FriendRequestDecision::kApprove : FriendRequestDecision::kPending;
    }
    if (policy == "nonblacklist") {
        return isBlacklisted ? FriendRequestDecision::kPending : FriendRequestDecision::kApprove;
    }
    if (policy == "reject") return FriendRequestDecision::kReject;
    return FriendRequestDecision::kPending;
}

} // namespace dice
