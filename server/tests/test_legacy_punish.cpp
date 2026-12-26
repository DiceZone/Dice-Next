#include "test_framework.h"
#include "adapter/onebot_member_snapshot.h"
#include "service/legacy_punish.h"
#include "common/auto_cleanup.h"
#include "service/notice_event_text.h"
#include <string>

namespace {
dice::BotEvent kickEvent() {
    dice::BotEvent event;
    event.type = dice::EventType::kGroupDecrease;
    event.subType = "kick_me";
    event.groupId = "90001";
    event.selfId = "10001";
    event.userId = "10001";
    event.operatorId = "20002";
    event.platform = "onebot_v11";
    event.adapterId = "onebot:10001";
    return event;
}
dice::BotEvent muteEvent() {
    dice::BotEvent event;
    event.type = dice::EventType::kGroupBan;
    event.subType = "ban";
    event.platform = "onebot_v11";
    event.groupId = "90001";
    event.selfId = "10001";
    event.userId = "10001";
    event.operatorId = "20002";
    event.extra = {{"duration", 60}};
    return event;
}
dice::legacy_punish::Flags on() {
    return {true, false};
}
dice::legacy_punish::Parties ordinary() {
    return {};
}
}

TEST(LegacyPunish, NamedKickerIsBannedWhenListening) {
    using namespace dice::legacy_punish;
    const auto event = kickEvent();
    const auto decision = decideKick(event, KickSubject::Self, on(), ordinary());
    ASSERT_TRUE(decision.banOperator);
    ASSERT_TRUE(decision.clearCleanupExempt);
    ASSERT_FALSE(decision.banInviter);
}

TEST(LegacyPunish, LeaveEchoAfterOwnRequestIsNotAKick) {
    using namespace dice::legacy_punish;
    auto event = kickEvent();
    event.operatorId.clear();
    dice::notice::LeaveIntent intent;
    intent.operation = "dismiss";
    intent.cause = "指令 .dismiss";
    const auto id = dice::notice::LeaveIntents::instance().remember(
        event.adapterId, event.platform, event.groupId, intent);
    struct Guard { uint64_t id; ~Guard() { dice::notice::LeaveIntents::instance().cancel(id); } } guard{id};
    dice::notice::reconcileOwnLeaveEcho(event);
    ASSERT_EQ(event.subType, std::string("leave"));
    ASSERT_TRUE(kickSubject(event, false) == KickSubject::None);
    const auto decision = decideKick(event, kickSubject(event, false), on(), ordinary());
    ASSERT_FALSE(decision.banOperator);
    ASSERT_FALSE(decision.clearCleanupExempt);
}

TEST(LegacyPunish, EmptyZeroOrSelfOperatorNeverBanned) {
    using namespace dice::legacy_punish;
    for (const auto* operatorId : {"", "0", "10001"}) {
        auto event = kickEvent();
        event.operatorId = operatorId;
        const auto decision = decideKick(event, KickSubject::Self, on(), ordinary());
        ASSERT_FALSE(decision.banOperator);
        ASSERT_FALSE(decision.banInviter);
    }
}

TEST(LegacyPunish, TrustWhitelistExemptGroupAndDisabledSwitchSkipBan) {
    using namespace dice::legacy_punish;
    const auto event = kickEvent();
    Parties exemptOperator = ordinary();
    exemptOperator.operatorExempt = true;
    ASSERT_FALSE(decideKick(event, KickSubject::Self, on(), exemptOperator).banOperator);
    Parties exemptGroup = ordinary();
    exemptGroup.groupExempt = true;
    ASSERT_FALSE(decideKick(event, KickSubject::Self, on(), exemptGroup).banOperator);
    ASSERT_FALSE(decideKick(event, KickSubject::Self, {false, true}, ordinary()).banOperator);
}

TEST(LegacyPunish, InviterChainOnlyForSelfKickWhenEnabled) {
    using namespace dice::legacy_punish;
    Flags flags{true, true};
    Parties parties = ordinary();
    parties.inviterExempt = false;
    const auto self = decideKick(kickEvent(), KickSubject::Self, flags, parties);
    ASSERT_TRUE(self.banOperator);
    ASSERT_TRUE(self.banInviter);
    auto other = kickEvent();
    other.userId = "40004";
    other.subType = "kick";
    other.memberIsRobot = false;
    const auto witness = decideKick(other, kickSubject(other, true), flags, parties);
    ASSERT_TRUE(witness.banOperator);
    ASSERT_FALSE(witness.banInviter);
    parties.inviterExempt = true;
    ASSERT_FALSE(decideKick(kickEvent(), KickSubject::Self, flags, parties).banInviter);
}

TEST(LegacyPunish, OtherPlatformsNeverAutoBlacklistOnRemovalWitnessOrMute) {
    using namespace dice::legacy_punish;
    const Flags flags{true, true};
    Parties parties = ordinary();
    parties.inviterExempt = false;
    for (const auto* platform : {"qq_official", "discord", "kook", "unknown", ""}) {
        auto event = kickEvent();
        event.platform = platform;
        event.subType = "removed";
        for (const auto subject : {KickSubject::Self, KickSubject::OtherDice}) {
            if (subject == KickSubject::OtherDice) {
                event.userId = "40004";
                event.subType = "kick";
            }
            ASSERT_TRUE(kickSubject(event, true) == subject);
            for (const auto flag : {std::optional<bool>{}, std::optional<bool>{true}, std::optional<bool>{false}}) {
                event.memberIsRobot = flag;
                const auto decision = decideKick(event, subject, flags, parties);
                ASSERT_TRUE(decision.logOnly);
                ASSERT_FALSE(decision.banOperator);
                ASSERT_FALSE(decision.banInviter);
                ASSERT_FALSE(decision.clearCleanupExempt);
            }
        }
        auto mute = muteEvent();
        mute.platform = platform;
        const auto muted = decideMute(mute, true, flags, parties);
        ASSERT_FALSE(muted.banOperator);
        ASSERT_FALSE(muted.banInviter);
        ASSERT_TRUE(muted.leaveGroup);
    }
}

TEST(LegacyPunish, OneBotAndMilkyStillApplyConfiguredSelfPenalties) {
    using namespace dice::legacy_punish;
    Parties parties = ordinary();
    parties.inviterExempt = false;
    for (const auto* platform : {"onebot_v11", "milky"}) {
        auto kick = kickEvent();
        kick.platform = platform;
        auto mute = muteEvent();
        mute.platform = platform;
        for (const bool enabled : {false, true}) {
            const Flags flags{enabled, true};
            const auto kicked = decideKick(kick, kickSubject(kick, false), flags, parties);
            const auto muted = decideMute(mute, true, flags, parties);
            ASSERT_EQ(kicked.banOperator, enabled);
            ASSERT_EQ(kicked.banInviter, enabled);
            ASSERT_EQ(muted.banOperator, enabled);
            ASSERT_EQ(muted.banInviter, enabled);
        }
    }
}

TEST(LegacyPunish, OnlyConfirmedOrdinaryQQAccountTriggersWitnessBan) {
    using namespace dice::legacy_punish;
    auto event = kickEvent();
    event.userId = "40004";
    event.subType = "kick";
    ASSERT_TRUE(kickSubject(event, true) == KickSubject::OtherDice);
    ASSERT_TRUE(kickSubject(event, false) == KickSubject::None);
    for (const auto* platform : {"onebot_v11", "milky"}) {
        event.platform = platform;
        for (const auto flag : {std::optional<bool>{}, std::optional<bool>{true}}) {
            event.memberIsRobot = flag;
            const auto skipped = decideKick(event, kickSubject(event, true), {true, true}, ordinary());
            ASSERT_TRUE(skipped.logOnly);
            ASSERT_FALSE(skipped.banOperator);
            ASSERT_FALSE(skipped.banInviter);
            ASSERT_FALSE(skipped.clearCleanupExempt);
        }
        event.memberIsRobot = false;
        const auto decision = decideKick(event, kickSubject(event, true), on(), ordinary());
        ASSERT_TRUE(decision.banOperator);
        ASSERT_TRUE(decision.clearCleanupExempt);
        ASSERT_FALSE(decision.logOnly);
    }
    event = kickEvent();
    event.memberIsRobot = true;
    ASSERT_TRUE(decideKick(event, kickSubject(event, true), on(), ordinary()).banOperator);
}

TEST(LegacyPunish, QQRobotSnapshotIsScopedToOneGroupAndMembership) {
    using namespace dice::onebot_members;
    using nlohmann::json;
    std::map<std::string, Snapshot> members;
    members["901"] = snapshot(json::array({
        {{"user_id", 42}, {"is_robot", true}}, {{"user_id", "43"}, {"is_robot", false}},
        {{"user_id", 44}, {"is_robot", "false"}}, {{"user_id", 45}, {"group_id", 902}, {"is_robot", false}}
    }), "901");
    members["901"].remember("42", {{"nickname", "renamed"}}, "901");
    ASSERT_FALSE(membershipRobotFlag(members, "902", "42", {}, false).has_value());
    ASSERT_TRUE(membershipRobotFlag(members, "901", "42", {}, false) == true);
    ASSERT_FALSE(membershipRobotFlag(members, "901", "42", {}, false).has_value());
    ASSERT_TRUE(membershipRobotFlag(members, "901", "43", {}, false) == false);
    ASSERT_FALSE(membershipRobotFlag(members, "901", "44", {}, false).has_value());
    ASSERT_FALSE(membershipRobotFlag(members, "901", "45", {}, false).has_value());
    members["901"].remember("42", {{"user_id", 42}, {"is_robot", false}}, "901");
    membershipRobotFlag(members, "901", "42", {}, true);
    ASSERT_FALSE(membershipRobotFlag(members, "901", "42", {}, false).has_value());
}

TEST(LegacyPunish, QQWitnessUsesTargetNotOperatorOrReceivingBot) {
    using namespace dice::onebot_members;
    using nlohmann::json;
    std::map<std::string, Snapshot> members;
    json notice = {{"user_id", 42}, {"operator_id", 99}, {"official_bot_uin", "10001"},
                   {"member", {{"user_id", 99}, {"is_robot", false}}}};
    ASSERT_FALSE(membershipRobotFlag(members, "901", "42", notice, false).has_value());
    notice["member"]["user_id"] = 42;
    ASSERT_TRUE(membershipRobotFlag(members, "901", "42", notice, false) == false);
    members["901"].remember("42", {{"is_robot", true}}, "901");
    ASSERT_TRUE(membershipRobotFlag(members, "901", "42", notice, false) == true);
}

TEST(LegacyPunish, MuteSelfLeavesAndBansNamedOperator) {
    using namespace dice::legacy_punish;
    const auto event = muteEvent();
    const auto decision = decideMute(event, true, on(), ordinary());
    ASSERT_TRUE(decision.banOperator);
    ASSERT_TRUE(decision.leaveGroup);
    ASSERT_TRUE(decision.clearCleanupExempt);
}

TEST(LegacyPunish, MuteLiftWholeGroupAndForeignTargetAreIgnored) {
    using namespace dice::legacy_punish;
    auto lift = muteEvent();
    lift.subType = "lift_ban";
    ASSERT_FALSE(decideMute(lift, true, on(), ordinary()).leaveGroup);
    auto whole = muteEvent();
    whole.subType = "whole_ban";
    whole.userId = "0";
    ASSERT_FALSE(decideMute(whole, true, on(), ordinary()).leaveGroup);
    ASSERT_FALSE(decideMute(muteEvent(), false, on(), ordinary()).leaveGroup);
    auto zero = muteEvent();
    zero.extra = {{"duration", 0}};
    ASSERT_FALSE(decideMute(zero, true, on(), ordinary()).banOperator);
}

TEST(LegacyPunish, MuteDoesNotBanOtherDiceOperator) {
    using namespace dice::legacy_punish;
    Parties parties = ordinary();
    parties.operatorIsDiceBot = true;
    const auto decision = decideMute(muteEvent(), true, {true, true}, parties);
    ASSERT_FALSE(decision.banOperator);
    ASSERT_TRUE(decision.leaveGroup);
}

TEST(LegacyPunish, CleanupCopyKeysMatchOriginalPaths) {
    using namespace dice::legacy_punish;
    ASSERT_EQ(std::string(cleanupLeaveKey(CleanupLeave::Idle)), std::string("event.leave_unused"));
    ASSERT_EQ(std::string(cleanupLeaveKey(CleanupLeave::BlackMember)), std::string("event.blacklist_member_leave"));
    ASSERT_EQ(std::string(cleanupLeaveKey(CleanupLeave::BlackAdmin)), std::string("event.blacklist_admin_leave"));
    ASSERT_EQ(std::string(cleanupLeaveKey(CleanupLeave::Oversize)), std::string("event.leave_oversize"));
}

TEST(AutoCleanup, IdleDaysUsesWholeUtcDays) {
    constexpr std::time_t now = 1762300800; // 2025-11-05 00:00:00 UTC
    ASSERT_EQ(dice::auto_cleanup::idleDays("2025-11-04T00:00:00Z", now), 1);
    ASSERT_EQ(dice::auto_cleanup::idleDays("2025-10-06T00:00:00Z", now), 30);
    ASSERT_EQ(dice::auto_cleanup::idleDays("", now), 0);
    ASSERT_EQ(dice::auto_cleanup::idleDays("2025-11-04", now), 0);
}
