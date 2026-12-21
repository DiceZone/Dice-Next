// ─── Outgoing confirmation and own-account copies ─────────────────────
// A message the bot sends is shown in the chat window once the platform
// confirms it, by its answer or by pushing the bot's own copy back. The copy
// is never recorded a second time, however late it comes, and a send that is
// never confirmed is reported instead of being treated as delivered.

#include "test_framework.h"
#include "../src/adapter/outgoing_tracker.h"

#include <string>
#include <vector>

using namespace dice;

namespace {

OutgoingTracker::Send groupSend(const std::string& text, int images = 0, OutgoingTracker::Notify notify = {}) {
    OutgoingTracker::Send send;
    send.scope = "g:1001";
    send.text = text;
    send.images = images;
    send.record.type = MessageType::kGroup;
    send.record.targetId = "1001";
    send.record.rawContent = text;
    send.record.fromSelf = true;
    send.notify = std::move(notify);
    return send;
}

}  // namespace

TEST(OutgoingTracker, AnswerRecordsOnceAndLaterCopyIsSwallowed) {
    OutgoingTracker tracker;
    tracker.submit("1", groupSend("希亞的回覆"), 100);
    auto events = tracker.answered("1", true, "555", {}, 101);
    ASSERT_EQ(events.size(), size_t(1));
    ASSERT_TRUE(events[0].recordIt);
    ASSERT_EQ(events[0].record.id, std::string("555"));

    // The copy arrives 40 s later (a slow upload): it is ours, not a message
    // typed on another client, and nothing is recorded again.
    std::vector<OutgoingTracker::Event> again;
    ASSERT_TRUE(tracker.echo("g:1001", "希亞的回覆", 0, "555", 141, again));
    ASSERT_TRUE(again.empty());
}

TEST(OutgoingTracker, CopyBeforeAnswerConfirmsAndAnswerAddsNothing) {
    OutgoingTracker tracker;
    tracker.submit("1", groupSend("ok"), 100);
    std::vector<OutgoingTracker::Event> events;
    ASSERT_TRUE(tracker.echo("g:1001", "ok", 0, "9", 102, events));
    ASSERT_EQ(events.size(), size_t(1));
    ASSERT_EQ(events[0].record.id, std::string("9"));
    ASSERT_TRUE(tracker.answered("1", true, "9", {}, 103).empty());
}

TEST(OutgoingTracker, ImageOnlySendIsRecognisedByImageCount) {
    OutgoingTracker tracker;
    tracker.submit("1", groupSend("", 1), 100);
    std::vector<OutgoingTracker::Event> events;
    ASSERT_FALSE(tracker.echo("g:1001", "", 2, {}, 101, events));
    ASSERT_FALSE(tracker.echo("g:2002", "", 1, {}, 101, events));
    ASSERT_TRUE(tracker.echo("g:1001", "", 1, {}, 101, events));
    ASSERT_EQ(events.size(), size_t(1));
}

TEST(OutgoingTracker, MessageTypedElsewhereIsNotOurs) {
    OutgoingTracker tracker;
    tracker.submit("1", groupSend("骰娘回覆"), 100);
    std::vector<OutgoingTracker::Event> events;
    ASSERT_FALSE(tracker.echo("g:1001", "希亞在手機上打的", 0, "77", 101, events));
    ASSERT_TRUE(events.empty());
}

TEST(OutgoingTracker, IdenticalTextsEachMatchOneCopy) {
    OutgoingTracker tracker;
    tracker.submit("1", groupSend("1"), 100);
    tracker.submit("2", groupSend("1"), 100);
    std::vector<OutgoingTracker::Event> events;
    ASSERT_TRUE(tracker.echo("g:1001", "1", 0, {}, 101, events));
    ASSERT_TRUE(tracker.echo("g:1001", "1", 0, {}, 101, events));
    ASSERT_FALSE(tracker.echo("g:1001", "1", 0, {}, 101, events));
    ASSERT_EQ(events.size(), size_t(2));
}

TEST(OutgoingTracker, RefusalNotifiesAndRecordsNothing) {
    OutgoingTracker tracker;
    std::string error;
    auto outcome = OutgoingTracker::Outcome::kSent;
    tracker.submit("1", groupSend("x", 0, [&](OutgoingTracker::Outcome o, const std::string&, const std::string& e) {
        outcome = o;
        error = e;
    }), 100);
    auto events = tracker.answered("1", false, {}, "平台拒绝发送（错误码 120）：禁言中", 101);
    ASSERT_EQ(events.size(), size_t(1));
    ASSERT_FALSE(events[0].recordIt);
    events[0].notify(events[0].outcome, events[0].messageId, events[0].error);
    ASSERT_TRUE(outcome == OutgoingTracker::Outcome::kFailed);
    ASSERT_EQ(error, std::string("平台拒绝发送（错误码 120）：禁言中"));
    std::vector<OutgoingTracker::Event> none;
    ASSERT_FALSE(tracker.echo("g:1001", "x", 0, {}, 102, none));
}

TEST(OutgoingTracker, NeverConfirmedIsReportedAfterTwoMinutes) {
    OutgoingTracker tracker;
    tracker.submit("1", groupSend("x"), 100);
    ASSERT_TRUE(tracker.sweep(100 + OutgoingTracker::kConfirmSeconds - 1).empty());
    auto events = tracker.sweep(100 + OutgoingTracker::kConfirmSeconds);
    ASSERT_EQ(events.size(), size_t(1));
    ASSERT_TRUE(events[0].outcome == OutgoingTracker::Outcome::kUnconfirmed);
    ASSERT_FALSE(events[0].recordIt);
    ASSERT_EQ(tracker.size(), size_t(0));
}

TEST(OutgoingTracker, ConfirmedEntriesExpireAfterTheEchoWindow) {
    OutgoingTracker tracker;
    tracker.submit("1", groupSend("x"), 100);
    tracker.answered("1", true, "5", {}, 100);
    ASSERT_TRUE(tracker.sweep(100 + OutgoingTracker::kEchoSeconds - 1).empty());
    ASSERT_EQ(tracker.size(), size_t(1));
    tracker.sweep(100 + OutgoingTracker::kEchoSeconds);
    ASSERT_EQ(tracker.size(), size_t(0));
}

TEST(OutgoingTracker, RetryKeepsTheRegistrationAndCancelDropsIt) {
    OutgoingTracker tracker;
    tracker.submit("imglocal:1", groupSend("pic", 1), 100);
    tracker.retried("imglocal:1", "imgb64:2");
    ASSERT_FALSE(tracker.tracks("imglocal:1"));
    ASSERT_TRUE(tracker.tracks("imgb64:2"));
    ASSERT_EQ(tracker.answered("imgb64:2", true, "8", {}, 101).size(), size_t(1));

    tracker.submit("3", groupSend("lost"), 100);
    tracker.cancel("3");
    std::vector<OutgoingTracker::Event> events;
    ASSERT_FALSE(tracker.echo("g:1001", "lost", 0, {}, 101, events));
}
