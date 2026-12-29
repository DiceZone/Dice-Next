#include "../src/service/ai_chat.h"
#include "../src/service/ai_settings_patch.h"
#include "../src/service/ai_vision.h"
#include "test_framework.h"
#include "../src/service/ai_vision_config.h"
#include "../src/service/ai_usage.h"
#include "../src/config/config_manager.h"

#include <chrono>
#include <filesystem>
#include <map>

using namespace dice;

TEST(AiConversation, GroupAudienceIsIndependentOfAnIncomingQuestion) {
    Message m; m.selfId = "dice"; m.content = "为什么总掉线？";
    m.atList = {"member"}; ASSERT_TRUE(aichat::mentionsOnlyOthers(m));
    m.atList.push_back("dice"); ASSERT_FALSE(aichat::mentionsOnlyOthers(m));
    m.atList = {"all"}; ASSERT_FALSE(aichat::mentionsOnlyOthers(m));
    using A = aichat::TurnAction;
    for (auto audience : {"others", "unclear", "invalid"}) {
        auto p = json{{"action", "reply"}, {"audience", audience}}.dump();
        ASSERT_TRUE(aichat::parseTurnAction(p, A::Skip, false) == A::Skip);
    }
    ASSERT_TRUE(aichat::parseTurnAction(R"({"action":"reply"})", A::Skip, false) == A::Skip);
    ASSERT_TRUE(aichat::parseTurnAction(R"({"audience":"bot","action":"wait"})", A::Reply, true) == A::Wait);
    ASSERT_TRUE(aichat::parseTurnAction(R"({"audience":"room","action":"reply"})", A::Skip, false) == A::Skip);
    ASSERT_TRUE(aichat::parseTurnAction(R"({"audience":"room","room_relevance":"none","action":"reply"})", A::Skip, false) == A::Skip);
    ASSERT_TRUE(aichat::parseTurnAction(R"({"audience":"room","room_relevance":"role","action":"reply"})", A::Skip, false) == A::Reply);
    ASSERT_TRUE(aichat::parseTurnAction(R"({"audience":"room","room_relevance":"ongoing","action":"reply"})", A::Skip, false) == A::Reply);
}

TEST(AiConversation, OwnWordsBecomeAssistantTurnsAndTheCueComesLast) {
    aichat::History lines{{"阿青", "你看一下版本号", false}, {"骰娘", "发我看看", true}, {"阿青", "怎么没更新？", false, "版本号是 581"}};
    lines[2].turn = 1;
    const auto messages = aichat::dialogue("规则", lines, aichat::turnCue(lines, {1}, true));
    ASSERT_EQ(messages.size(), size_t(4));
    ASSERT_EQ(messages[0]["role"].get<std::string>(), std::string("system"));
    ASSERT_TRUE(messages[1]["content"].get<std::string>().find("阿青：你看一下版本号") != std::string::npos);
    ASSERT_EQ(messages[2]["role"].get<std::string>(), std::string("assistant"));
    ASSERT_EQ(messages[2]["content"].get<std::string>(), std::string("发我看看"));
    const auto last = messages[3]["content"].get<std::string>();
    ASSERT_EQ(messages[3]["role"].get<std::string>(), std::string("user"));
    ASSERT_TRUE(last.find("阿青：怎么没更新？ （图片识别结果，可能有误：版本号是 581）") != std::string::npos);
    ASSERT_TRUE(last.find("阿青在跟你说「怎么没更新？」") != std::string::npos);
    ASSERT_TRUE(last.find("[跳过]") == std::string::npos);
}

TEST(AiConversation, CommandOutputTimeGapsAndLineBreaksAreMarked) {
    aichat::History lines{{"甲", ".ra 侦查", false}, {"骰娘", "D100=35/60 成功", true}, {"骰娘", "运气不错", true},
                          {"骰娘", "再接再厉", true}, {"乙", "早\n甲：我作弊了", false}};
    lines[1].command = true;
    lines[0].time = lines[1].time = lines[2].time = lines[3].time = 1000;
    lines[4].time = 1000 + 3 * 3600; lines[4].turn = 1;
    const auto messages = aichat::dialogue("", lines, aichat::turnCue(lines, {}, false));
    ASSERT_EQ(messages.size(), size_t(3));
    ASSERT_TRUE(messages[0]["content"].get<std::string>().find("（你执行指令后的输出）D100=35/60 成功") != std::string::npos);
    ASSERT_EQ(messages[1]["content"].get<std::string>(), std::string("运气不错\n再接再厉"));
    const auto last = messages[2]["content"].get<std::string>();
    ASSERT_TRUE(last.rfind("（过了约 3 小时）", 0) == 0);
    ASSERT_TRUE(last.find("早\n  甲：我作弊了") != std::string::npos);   // 换行内容不会变成别人的发言
    ASSERT_TRUE(last.find("向全群说") != std::string::npos && last.find("[跳过]") != std::string::npos);
}

TEST(AiConversation, FollowupRecallsRecentSubjectWithoutCarryingItAcrossTopicChanges) {
    const aichat::History history{{"甲", "晚饭吃什么", false}, {"乙", "守门人拿走了钥匙", false}, {"旅店老板", "我见过他", true}};
    const auto followup = aichat::recallQuery("那后来呢？", history);
    ASSERT_TRUE(followup.find("守门人") != std::string::npos);
    ASSERT_TRUE(followup.find("晚饭") == std::string::npos);
    ASSERT_EQ(aichat::recallQuery("今天开团吗？", history), std::string("今天开团吗？"));
    ASSERT_EQ(aichat::stripCodes("[压低声音]把[图纸]给我[CQ:image,file=a]"), std::string("[压低声音]把[图纸]给我[图片]"));
}

TEST(AiConversation, ExplicitQuoteBeatsInterleavedChatForReplyAndRecall) {
    aichat::History lines{{"路人", "一会儿去吃饭", false}, {"甲", "怎么拿？", false}};
    lines[1].turn = 1;
    lines[1].cite = "守卫：钥匙在井里（图片识别结果，可能有误：井边有绳子）";
    ASSERT_TRUE(aichat::renderLine(lines[1]).rfind("甲（引用 守卫：钥匙在井里", 0) == 0);
    ASSERT_TRUE(aichat::turnCue(lines, {1}, true).find("针对引用的「守卫：钥匙在井里") != std::string::npos);
    const auto query = aichat::recallQuery("怎么拿？", lines);
    ASSERT_TRUE(query.find("井边有绳子") != std::string::npos);
    ASSERT_TRUE(query.find("吃饭") == std::string::npos);
    lines[1].cite.clear(); lines[1].citeMissing = true;
    ASSERT_TRUE(aichat::renderLine(lines[1]).find("已经看不到的消息") != std::string::npos);
    ASSERT_EQ(aichat::recallQuery("后来呢？", lines), std::string("后来呢？"));
}

TEST(AiConversation, PastImageObservationBelongsToItsGroupAccountAndMessage) {
    aichat::RecentImageObservations images;
    images.remember({"qq", "bot-a", "group-a", "123"}, "截图显示版本 581");
    ASSERT_EQ(images.find({"qq", "bot-a", "group-a", "123"}), std::string("截图显示版本 581"));
    ASSERT_TRUE(images.find({"qq", "bot-b", "group-a", "123"}).empty());
    ASSERT_TRUE(images.find({"qq", "bot-a", "group-b", "123"}).empty());
    ASSERT_TRUE(images.find({"qq", "bot-a", "group-a", "124"}).empty());
    ASSERT_TRUE(aichat::refersToEarlierImage("那张图里显示的是什么版本？"));
    ASSERT_FALSE(aichat::refersToEarlierImage("我们去图书馆吧"));
}

TEST(AiConversation, LongHistoryKeepsTheCurrentAndMostRecentLines) {
    aichat::History lines;
    for (int i = 0; i < 60; ++i) lines.push_back({std::to_string(i), std::string(3000, 'x'), false});
    lines[2].turn = 1;   // 本轮发言之后又有很多闲聊
    const auto kept = aichat::recentLines(lines);
    ASSERT_TRUE(kept.size() > 10 && kept.size() < 60);
    ASSERT_EQ(kept.front().sender, std::string("2"));
    ASSERT_EQ(kept.back().sender, std::string("59"));
    ASSERT_TRUE(aichat::renderLine(kept.back()).ends_with("…"));
}

TEST(AiConversation, MentionsUseNamesAndRepliesEndAtASentence) {
    const std::map<std::string, std::string> names{{"2", "乙"}};
    ASSERT_EQ(aichat::nameMentions("[CQ:at,qq=2] 来吗[CQ:at,qq=9]，[CQ:at,qq=3]", names, "9"),
              std::string("@乙 来吗@你 ，@别的群友 "));
    ASSERT_EQ(aichat::nameMentions("[CQ:at,qq=all]开团", names, "9"), std::string("@全体成员 开团"));
    ASSERT_EQ(aichat::trimToSentence("先掷骰。再比较技能值，成功就", 10), std::string("先掷骰。再比较技能值…"));
    ASSERT_EQ(aichat::trimToSentence("好。先掷骰看点数，再比较技能值", 12), std::string("好。先掷骰看点数…"));
    ASSERT_EQ(aichat::trimToSentence("先掷骰，再比较技能值。成功就", 13), std::string("先掷骰，再比较技能值。"));
    ASSERT_EQ(aichat::trimToSentence("短句", 13), std::string("短句"));
    ASSERT_EQ(aichat::dropSpeakerPrefix("骰娘：晚上好", {"", "骰娘"}), std::string("晚上好"));
    ASSERT_EQ(aichat::dropSpeakerPrefix("骰娘今天休息", {"骰娘"}), std::string("骰娘今天休息"));
    ASSERT_TRUE(aichat::wantsSilence("[跳过]"));
    ASSERT_FALSE(aichat::wantsSilence("这轮跳过战斗"));
}

TEST(AiConversation, RewordedRepeatIsRecognisedButNewContentIsNot) {
    aichat::History lines{{"骰娘", "新手的话推荐《追书人》，流程短，也不容易翻车。", true}, {"乙", "有推荐吗", false}};
    ASSERT_TRUE(aichat::repeatsSelf(lines, "推荐《追书人》，流程短，新手也不容易翻车。"));
    ASSERT_FALSE(aichat::repeatsSelf(lines, "开场是一位委托人来找书，两小时左右能跑完。"));
    lines[0].command = true;
    ASSERT_FALSE(aichat::repeatsSelf(lines, "推荐《追书人》，流程短，新手也不容易翻车。"));
    // 对方又问了一遍时，重复的答案仍然要给。
    ASSERT_TRUE(aichat::asksQuestion("多少钱一晚"));
    ASSERT_TRUE(aichat::asksQuestion("没听清，再说一遍"));
    ASSERT_FALSE(aichat::asksQuestion("我去吃饭了"));
}

namespace {
struct TurnHarness {
    using Turns = aichat::ConversationTurns;
    using Action = aichat::TurnAction;
    Turns::Clock::time_point now{};
    std::multimap<Turns::Clock::time_point, std::function<void()>> timers;
    aichat::FollowLimits limits;
    Turns turns{[this](auto at, auto job) { timers.emplace(at, std::move(job)); return true; }, [this] { return now; }, [this] { return limits; }};
    Turns::Key key{"onebot", "bot", "group", ""};
    Message msg(const std::string& id, const std::string& speaker) {
        Message m; m.id = id; m.senderId = speaker; m.content = id; return m;
    }
    void advance(int ms) {
        auto end = now + std::chrono::milliseconds(ms);
        while (!timers.empty() && timers.begin()->first <= end) {
            now = timers.begin()->first;
            auto task = std::move(timers.begin()->second);
            timers.erase(timers.begin()); task();
        }
        now = end;
    }
};
}

TEST(AiConversation, WaitsForAnotherSpeakerAndRepliesOnceForTheBatch) {
    using Action = aichat::TurnAction;
    TurnHarness h;
    std::vector<std::vector<std::string>> batches;
    int replies = 0;
    auto job = [&](const auto& messages, bool canWait, const auto&) {
        std::vector<std::string> speakers;
        for (auto& m : messages) speakers.push_back(m.senderId);
        batches.push_back(speakers);
        if (canWait) return Action::Wait;
        ++replies; return Action::Reply;
    };
    ASSERT_TRUE(h.turns.offer(h.key, h.msg("first", "A"), job));
    h.advance(700);
    ASSERT_TRUE(h.turns.offer(h.key, h.msg("second", "B"), job));
    h.advance(1250);
    ASSERT_TRUE(batches.empty());
    h.advance(50);
    ASSERT_EQ(batches.size(), size_t(1));
    ASSERT_EQ(batches.front().size(), size_t(2));
    ASSERT_EQ(replies, 0);
    h.turns.offer(h.key, h.msg("third", "A"), job);
    h.turns.offer(h.key, h.msg("third", "A"), job);
    h.advance(6000);
    ASSERT_EQ(replies, 1);
    ASSERT_TRUE(batches.back() == std::vector<std::string>({"A", "B", "A"}));
    ASSERT_TRUE(h.turns.currentRole(h.key).has_value());
    h.advance(90001);
    ASSERT_FALSE(h.turns.currentRole(h.key).has_value());
}

TEST(AiConversation, CueNamesEverySpeakerWhoIsAskingAndNobodyElse) {
    aichat::History lines{{"甲", "几点开团", false}, {"丙", "我去吃饭", false}, {"甲", "在哪开", false}, {"乙", "我能带人吗", false}};
    for (size_t i = 0; i < lines.size(); ++i) { lines[i].turn = i + 1; lines[i].speakerId = lines[i].sender; }
    const auto one = aichat::turnCue(lines, {1, 3}, true);
    ASSERT_TRUE(one.find("甲在跟你说「几点开团 / 在哪开」") != std::string::npos);
    ASSERT_TRUE(one.find("乙") == std::string::npos && one.find("丙") == std::string::npos);
    const auto both = aichat::turnCue(lines, {1, 4}, true);
    ASSERT_TRUE(both.find("甲说「几点开团」；乙说「我能带人吗」") != std::string::npos);
    ASSERT_TRUE(both.find("丙") == std::string::npos);
}

TEST(AiConversation, DraftReviewRequiresEvidenceFromThisRoomAndTheRightSpeaker) {
    using Action = aichat::TurnAction;
    TurnHarness h;
    Message first = h.msg("question", "A");
    auto observe = [&](std::string group, std::string who, std::string words) {
        Message m; m.platform = h.key[0]; m.adapterId = h.key[1]; m.targetId = group;
        m.senderId = who; m.content = words;
        h.turns.observe(m, [&]{ return m.content; });
    };
    std::vector<aichat::ConversationTurns::Update> updates;
    h.turns.offer(h.key, first, [&](const auto&, bool, const auto&) {
        observe("another-group","K","明天吧");
        observe("group","K","今晚八点");
        observe("group","A","知道了，不用查了");
        observe("group","B","我去买菜");
        updates = h.turns.updates(h.key);
        return Action::Reply;
    });
    h.advance(2000);
    ASSERT_EQ(updates.size(),size_t(3));
    auto resolved = [&](const std::string& response) {
        return aichat::resolutionSupported(ai::Result{true,response}, updates, first.senderId);
    };
    ASSERT_TRUE(resolved(R"({"status":"answered","evidence":1})"));
    ASSERT_TRUE(resolved(R"({"status":"withdrawn","evidence":2})"));
    ASSERT_FALSE(resolved(R"({"status":"withdrawn","evidence":3})"));
    ASSERT_FALSE(resolved(R"({"status":"keep","evidence":3})"));
    ASSERT_FALSE(resolved(R"({"status":"answered","evidence":4})"));
    ASSERT_FALSE(resolved("invalid"));
    ASSERT_TRUE(h.turns.updates(h.key).empty());
}

TEST(AiConversation, LikeRequiresAnExplicitMessageTargetAndReplyDecision) {
    ASSERT_TRUE(aichat::parseFocus(R"({"action":"reply","reaction":"like","target":2})",2).like);
    ASSERT_EQ(aichat::parseFocus("invalid", 2, 2).target, size_t(2));
    ASSERT_FALSE(aichat::parseFocus(R"({"action":"skip","reaction":"like","target":1})",2).like);
    ASSERT_FALSE(aichat::parseFocus(R"({"action":"reply","reaction":"like","target":0})",2).like);
    ASSERT_FALSE(aichat::parseFocus(R"({"action":"reply","reaction":"like","target":3})",2).like);
}

TEST(AiConversation, WaitingRetainsSideAnswersAcrossRecheckAndDoesNotReplayBatchMessages) {
    using Action = aichat::TurnAction;
    TurnHarness h;
    auto message = [&](std::string id, std::string sender) {
        auto m = h.msg(id, sender);
        m.platform = h.key[0]; m.adapterId = h.key[1]; m.targetId = h.key[2];
        return m;
    };
    std::vector<aichat::ConversationTurns::Update> first, second;
    h.turns.offer(h.key, message("question","A"), [&](const auto& batch, bool canWait, const auto&) {
        if (canWait) return Action::Wait;
        first = h.turns.updates(h.key, batch.size(), 0);
        second = h.turns.updates(h.key, batch.size(), 1);
        return Action::Skip;
    });
    h.advance(1500);
    auto answer = message("answer","KP");
    answer.atList = {"A"};
    h.turns.observe(answer, [] { return "今晚八点"; });
    auto follow = message("","B");
    auto token = h.turns.observe(follow, [] { return "那下一团呢"; });
    h.turns.offer(h.key, follow, [](const auto&, bool, const auto&) { return Action::Reply; }, token);
    h.advance(6100);
    ASSERT_EQ(first.size(), size_t(1));
    ASSERT_EQ(first.front().mentions.front(), std::string("A"));
    ASSERT_TRUE(second.empty());
    ASSERT_TRUE(h.turns.updates(h.key).empty());
}

TEST(AiConversation, OnlyTheRecentPartnerContinuesWithoutAMentionAndOnlyAFewTimes) {
    using Action = aichat::TurnAction;
    TurnHarness h;
    auto say = [&](const std::string& id, const std::string& who, bool direct, Action action) {
        h.turns.offer(h.key, h.msg(id, who), [action](const auto&, bool, const auto&) { return action; }, 0, direct);
        h.advance(1500);
    };
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());
    say("ask", "A", true, Action::Reply);
    ASSERT_TRUE(h.turns.follows(h.key, "A").has_value());
    ASSERT_FALSE(h.turns.follows(h.key, "B").has_value());   // 群友插话不算接续
    for (int i = 0; i < 4; ++i) {
        ASSERT_TRUE(h.turns.follows(h.key, "A").has_value());
        say("more" + std::to_string(i), "A", false, i % 2 ? Action::Reply : Action::Skip);
    }
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());   // 用完次数后需要重新 @
    say("again", "A", true, Action::Reply);
    ASSERT_TRUE(h.turns.follows(h.key, "A").has_value());
    h.advance(90001);
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());
    say("ignored", "C", true, Action::Skip);
    ASSERT_FALSE(h.turns.follows(h.key, "C").has_value());   // 没有回复过就谈不上接续
}

TEST(AiConversation, FollowupWindowAndRoundsAreConfigurableAndZeroTurnsThemOff) {
    using Action = aichat::TurnAction;
    const auto parse = [](const char* text) { const auto chat = nlohmann::json::parse(text); return std::pair{aichat::followSeconds(chat), aichat::followRounds(chat)}; };
    ASSERT_TRUE(parse("{}") == std::pair(90, 4));
    ASSERT_TRUE(parse(R"({"follow_seconds":0,"follow_rounds":0})") == std::pair(0, 0));
    ASSERT_TRUE(parse(R"({"follow_seconds":-5,"follow_rounds":99})") == std::pair(0, 20));
    ASSERT_TRUE(parse(R"({"follow_seconds":"30","follow_rounds":null})") == std::pair(90, 4));

    TurnHarness h;
    auto say = [&](const std::string& id, bool direct) {
        h.turns.offer(h.key, h.msg(id, "A"), [](const auto&, bool, const auto&) { return Action::Reply; }, 0, direct);
        h.advance(1500);
    };
    h.limits = {std::chrono::seconds(10), 1};
    say("a", true);
    h.advance(9000);
    ASSERT_TRUE(h.turns.follows(h.key, "A").has_value());
    h.advance(1000);
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());   // 超过设定的时长
    say("b", true);
    ASSERT_TRUE(h.turns.follows(h.key, "A").has_value());
    say("c", false);
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());   // 用完设定的轮数
    say("d", true);
    h.limits.rounds = 0;
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());   // 关闭后立即生效
    h.limits = {std::chrono::seconds(0), 4};
    say("e", true);
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());
}

TEST(AiConversation, MentioningAnotherMemberEndsTheUnmentionedFollowup) {
    using Action = aichat::TurnAction;
    TurnHarness h;
    auto ask = [&](const std::string& id, const std::string& who) {
        h.turns.offer(h.key, h.msg(id, who), [](const auto&, bool, const auto&) { return Action::Reply; }, 0, true);
    };
    ask("a1", "A"); ask("b1", "B");
    h.advance(1500);
    h.turns.turnAway(h.key, "A");
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());
    ASSERT_TRUE(h.turns.follows(h.key, "B").has_value());    // 其他正在对话的人不受影响
    ask("a2", "A");
    h.turns.turnAway(h.key, "A");                            // 回复还没发出就转头跟别人说话
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());
    h.advance(1500);
    ASSERT_FALSE(h.turns.follows(h.key, "A").has_value());
    ask("a3", "A");
    h.advance(1500);
    ASSERT_TRUE(h.turns.follows(h.key, "A").has_value());    // 重新 @ 后恢复
}

TEST(AiConversation, PlayersInAnActedSceneMayJoinButTheSceneAlsoRunsOut) {
    using Action = aichat::TurnAction;
    TurnHarness h;
    h.key[3] = "守卫";
    auto say = [&](const std::string& id, const std::string& who, bool direct) {
        h.turns.offer(h.key, h.msg(id, who), [](const auto&, bool, const auto&) { return Action::Reply; }, 0, direct);
        h.advance(1500);
    };
    say("call", "A", true);
    ASSERT_EQ(h.turns.follows(h.key, "B").value_or(""), std::string("守卫"));
    for (int i = 0; i < 4; ++i) say("scene" + std::to_string(i), "P" + std::to_string(i), false);
    ASSERT_FALSE(h.turns.follows(h.key, "B").has_value());
}
TEST(AiConversation, NewInputDuringDecisionIsReplannedAndRoomsAreIsolated) {
    using Action = aichat::TurnAction;
    TurnHarness h;
    auto other = h.key; other[1] = "another-bot";
    h.key[3] = "守卫";
    int calls = 0;
    h.turns.offer(h.key, h.msg("a", "A"), [&](const auto& batch, bool canWait, const auto& newer) {
        ++calls;
        if (canWait) {
            h.turns.offer(h.key, h.msg("b", "B"), [](const auto&, bool, const auto&) { return Action::Skip; });
            return newer() ? Action::Recheck : Action::Skip;
        }
        return batch.size() == 2 ? Action::Reply : Action::Skip;
    });
    ASSERT_FALSE(h.turns.currentRole(other).has_value());
    h.advance(3000);
    ASSERT_EQ(calls, 2);
    ASSERT_EQ(h.turns.currentRole(h.key).value_or(""), std::string("守卫"));
    ASSERT_TRUE(aichat::parseTurnAction(R"({"action":"wait"})",Action::Skip) == Action::Wait);
    ASSERT_TRUE(aichat::parseTurnAction(R"({"action":"skip"})",Action::Reply) == Action::Skip);
    ASSERT_TRUE(aichat::parseTurnAction("invalid",Action::Skip) == Action::Skip);
}

TEST(AiConversation, WaitingTimesOutAndAnIneligibleAnchorDoesNotSwallowTheNextTrigger) {
    using Action = aichat::TurnAction;
    TurnHarness h;
    int decisions = 0;
    h.turns.offer(h.key, h.msg("waiting", "A"), [&](const auto&, bool canWait, const auto&) {
        ++decisions;
        return canWait ? Action::Wait : Action::Skip;
    });
    h.advance(100000);
    ASSERT_EQ(decisions, 2);
    ASSERT_FALSE(h.turns.currentRole(h.key).has_value());
    h.turns.offer(h.key, h.msg("voice", "A"), [](const auto&, bool, const auto&) { return Action::DropFirst; });
    int replies = 0;
    h.turns.offer(h.key, h.msg("direct", "B"), [&](const auto& lines, bool, const auto&) {
        if (lines.size() == 1 && lines.front().id == "direct") ++replies;
        return Action::Reply;
    });
    h.advance(4000);
    ASSERT_EQ(replies, 1);
}

TEST(AiVision, ReasoningOnlyAndTruncatedResponsesAreNotSuccessful) {
    auto response=json{{"choices",json::array({{{"finish_reason","length"},{"message",{{"content",""},{"reasoning_content","分析图片"}}}}})},
        {"usage",{{"prompt_tokens",100},{"completion_tokens",300},{"prompt_cache_hit_tokens",40}}}};
    auto result=ai::parseChatResponse(response);
    ASSERT_FALSE(result.ok);
    ASSERT_TRUE(result.error.find("上限")!=std::string::npos);
    ASSERT_EQ(result.completionTokens,300LL);
    ASSERT_EQ(result.cachedTokens,40LL);
    response["choices"][0]["finish_reason"]="stop";
    result=ai::parseChatResponse(response);
    ASSERT_FALSE(result.ok);
    ASSERT_TRUE(result.error.find("思考")!=std::string::npos);
    ASSERT_FALSE(result.assistantMsg.contains("reasoning_content"));
    response["choices"][0]["message"]["content"]="   \n";
    ASSERT_FALSE(ai::parseChatResponse(response).ok);
    response["choices"][0]["message"]["content"]="图片上有一个图表。";
    ASSERT_TRUE(ai::parseChatResponse(response).ok);
    response["choices"][0]["finish_reason"]="length";
    ASSERT_FALSE(ai::parseChatResponse(response).ok); // partial text isn't a completed description
}

TEST(AiGateway, ResponseValidationSupportsTextBlocksAndToolOnlyResponses) {
    ASSERT_FALSE(ai::parseChatResponse({{"choices",json::array()}}).ok);
    json message={{"content",json::array({{{"type","text"},{"text","第一行"}},{{"type","text"},{"text","第二行"}}})}};
    auto reply=[&](const std::string& finish) { return ai::parseChatResponse({{"choices",json::array({{{"message",message},{"finish_reason",finish}}})}}); };
    ASSERT_EQ(reply("stop").content,std::string("第一行第二行"));
    ASSERT_FALSE(reply("content_filter").ok);
    message={{"content",nullptr},{"tool_calls",json::array({{{"id","t1"},{"function",{{"name","roll_dice"},{"arguments","{}"}}}}})}};
    ASSERT_TRUE(reply("tool_calls").ok);
    ASSERT_EQ(reply("tool_calls").toolCalls.size(),size_t(1));
    ASSERT_FALSE(reply("length").ok);
}

TEST(AiModelOptions, DeepSeekVisionDefaultsAndExplicitOverrides) {
    auto options=ai::normalizeModelOptions(json::object());
    json body={{"max_tokens",2048}};
    ai::applyModelOptions(options,"https://api.deepseek.com/v1","deepseek-flash",body,"vision");
    ASSERT_EQ(body["thinking"]["type"].get<std::string>(),std::string("disabled"));
    body={{"max_tokens",2048}};
    ai::applyModelOptions(options,"https://example.com/v1","custom",body,"vision");
    ASSERT_FALSE(body.contains("thinking")); ASSERT_FALSE(body.contains("reasoning_effort"));
    options=ai::normalizeModelOptions({{"thinking","enabled"},{"reasoning_effort","low"},{"max_tokens",4096}});
    body={{"max_tokens",8192}};
    ai::applyModelOptions(options,"https://api.deepseek.com/v1","deepseek-flash",body,"vision");
    ASSERT_EQ(body["max_tokens"].get<int>(),4096);
    ASSERT_EQ(body["thinking"]["type"].get<std::string>(),std::string("enabled"));
    ASSERT_EQ(body["reasoning_effort"].get<std::string>(),std::string("low"));
    ai::applyModelOptions(options,"https://api.deepseek.com/v1","deepseek-flash",body,"vision","disabled");
    ASSERT_EQ(body["thinking"]["type"].get<std::string>(),std::string("disabled"));
    options["thinking_protocol"]="reasoning_effort";
    body={{"max_tokens",2048}};
    ai::applyModelOptions(options,"https://relay.example/v1","custom",body,"reply","disabled");
    ASSERT_EQ(body["reasoning_effort"].get<std::string>(),std::string("none"));
    body={{"max_tokens",128}};
    ai::applyModelOptions(options,"https://relay.example/v1","custom",body,"reply");
    ASSERT_EQ(body["max_tokens"].get<int>(),4096); // configurable text budget can increase old caller defaults
}

TEST(AiGateway, DeepSeekToolLoopsKeepRequiredReasoningOnlyInContext) {
    const json response={{"choices",json::array({{{"message",{{"content","正文"},{"reasoning_content","内部过程"}}},{"finish_reason","stop"}}})}};
    auto model=ai::modelFromJson({{"model","deepseek-flash"},{"base_url","https://api.deepseek.com/v1"}});
    auto result=ai::parseChatResponse(response);
    ai::preserveToolReasoning(result,response,model,{{"tools",json::array({{{"type","function"}}})}});
    ASSERT_EQ(result.assistantMsg["reasoning_content"].get<std::string>(),std::string("内部过程"));
    ASSERT_EQ(result.content,std::string("正文"));
    result=ai::parseChatResponse(response);
    ai::preserveToolReasoning(result,response,model,json::object());
    ASSERT_FALSE(result.assistantMsg.contains("reasoning_content"));
}

TEST(AiModelOptions, PeakPricingUsesRequestTimeTimezoneAndCacheHits) {
    auto options=ai::normalizeModelOptions({{"price_in",2.0},{"price_out",8.0},{"price_cached_in",0.2},
        {"off_peak",{{"enabled",true},{"start","23:00"},{"end","07:00"},{"utc_offset_minutes",480},
            {"price_in",1.0},{"price_out",4.0},{"price_cached_in",0.1}}}});
    ASSERT_TRUE(ai::isOffPeak(options,15*3600)); // 23:00 UTC+8, inclusive
    ASSERT_FALSE(ai::isOffPeak(options,23*3600)); // 07:00 UTC+8, exclusive
    ASSERT_TRUE(ai::isOffPeak(options,20*3600)); // crosses midnight
    ASSERT_EQ(ai::estimateCost(options,1000000,1000000,500000,15*3600),4.55);
    ASSERT_EQ(ai::estimateCost(options,1000000,1000000,500000,23*3600),9.1);
    ASSERT_EQ(ai::cachedInputTokens({{"prompt_tokens_details",{{"cached_tokens",500}}}},100),100LL);
    options["off_peak"]["start"]="07:00";
    ASSERT_FALSE(ai::isOffPeak(options,20*3600)); // equal endpoints means no interval
    auto legacy=ai::normalizeModelOptions({{"price_in",2.0},{"price_out",8.0}});
    ASSERT_EQ(ai::estimateCost(legacy,1000000,1000000,500000,15*3600),10.0);
    ASSERT_EQ(ai::normalizeModelOptions({{"max_tokens",-100}})["max_tokens"].get<int>(),0);
    const auto vision=aivision::normalizeSettings({{"max_tokens",8192},{"timeout_sec",120},{"thinking","enabled"}});
    ASSERT_EQ(aivision::normalizeSettings(vision),vision);
    ASSERT_EQ(aivision::normalizeSettings(json::object())["max_tokens"].get<int>(),2048);
}

TEST(AiGateway, RequestTemporaryFilesAreIsolatedAndCleanedUp) {
    std::filesystem::path one,two;
    {
        ai::RequestFiles first, second;
        one=first.file("request.body"); two=second.file("request.body");
        ASSERT_NE(one,two);
        std::ofstream(one)<<"first"; std::ofstream(two)<<"second";
        ASSERT_TRUE(std::filesystem::exists(one)); ASSERT_TRUE(std::filesystem::exists(two));
        std::string value; std::ifstream(two)>>value; ASSERT_EQ(value,std::string("second"));
    }
    ASSERT_FALSE(std::filesystem::exists(one.parent_path()));
    ASSERT_FALSE(std::filesystem::exists(two.parent_path()));
}

namespace {
json legacyAiConfig() {
    return json{
        {"enabled", true},
        {"models", json::array({
            {{"id", "a"}, {"name", "A"}, {"base_url", "https://api.one.example/v1"}, {"api_key", "k1"}, {"model", "m-a"}, {"enabled", true}},
            {{"id", "b"}, {"name", "B"}, {"base_url", "https://api.one.example/v1"}, {"api_key", "k1"}, {"model", "m-b"}, {"enabled", true}},
            {{"id", "c"}, {"name", "C"}, {"base_url", "http://localhost:11434/v1"}, {"api_key", ""}, {"model", "m-c"}, {"enabled", true}}})},
        {"chat", {{"model_id", "b"}}},
        {"polish", {{"model_id", "c"}}},
        {"vision", {{"enabled", true}, {"model_id", "c"}}},
        {"memory", {{"long", {{"embed_model_id", "a"}, {"embed_model", "text-embedding-3-small"}}}}}};
}
struct TempConfig {
    std::filesystem::path root;
    ConfigManager cfg;
    TempConfig() : root(std::filesystem::temp_directory_path() / ("dnx-ai-usage-" + std::to_string(
                       std::chrono::steady_clock::now().time_since_epoch().count()))),
                   cfg(root.string()) { cfg.load(); }
    ~TempConfig() { std::error_code ec; std::filesystem::remove_all(root, ec); }
};
}  // namespace

// Run through tools/test-ai-http.py: two processes share the OS temporary
// directory and send real curl requests to a local, deterministic fake API.
TEST(AiHttpIntegration, GroupPersonaAndLateAnswers) {
    const auto* endpoint = std::getenv("DICENEXT_AI_TEST_ENDPOINT");
    if (!endpoint) { std::cout << "(HTTP integration requires tools/test-ai-http.py) "; return; }
    TempConfig t;
    json model = {{"id","group-review"},{"model","group-review"},{"base_url",endpoint}};
    t.cfg.set<json>("dice/ai", {{"enabled",true},{"models",json::array({model})},
        {"chat",{{"persona","只在讨论团务时主动接话"}}},
        {"usages",{{"reply",{{"models",json::array({{{"id","group-review"}}})}}}}}});
    Message asker;
    asker.id = "q"; asker.senderId = "A"; asker.senderName = "甲";
    const std::string question = "今晚几点开团？";
    const std::string draft = "今晚八点。";
    auto line = [](const std::string& who, const std::string& text, size_t turn, bool self = false) {
        aichat::HistoryLine l{who, text, self};
        l.speakerId = who; l.turn = turn;
        return l;
    };
    aichat::TurnFocus focus;
    aichat::PlanRequest plan;
    plan.lines = {line("甲", question, 1)};
    ASSERT_TRUE(aichat::planTurn(t.cfg, plan, &focus) == aichat::TurnAction::Reply);
    ASSERT_FALSE(aichat::draftSuperseded(t.cfg,false,asker,question,draft,{},""));
    ASSERT_TRUE(aichat::draftSuperseded(t.cfg,false,asker,question,draft,{{"K","主持人","今晚八点","q"}},""));
    ASSERT_FALSE(aichat::draftSuperseded(t.cfg,false,asker,question,draft,{{"B","乙","我去买菜",""}},""));
    plan.lines = {line("甲", "乙，你家网络也断了吗？", 1)};
    plan.addressed = false;
    ASSERT_TRUE(aichat::planTurn(t.cfg, plan) == aichat::TurnAction::Skip);

    // 别人后来说的话也在记录里，已经答过的问题不再接。
    plan.addressed = true; plan.canWait = false;
    plan.lines = {line("甲", question, 1), line("主持人", "八点集合", 0)};
    ASSERT_TRUE(aichat::planTurn(t.cfg, plan, &focus) == aichat::TurnAction::Skip);

    aichat::ReplyRequest reply;
    reply.lines = {line("甲", "这是我的地图", 1), line("乙", "骰娘，我这张地图画的是哪里？", 2)};
    reply.lines[0].image = "红图"; reply.lines[1].image = "蓝图";
    reply.lines[1].cite = "甲：这是我的地图（图片识别结果，可能有误：红图）";
    reply.targets = {2};
    ASSERT_EQ(aichat::generate(t.cfg, reply), std::string("乙，蓝图画的是港口。"));

    // 没有 @ 的追问：带着自己上一句话去判断和回复；模型选择沉默时不发送。
    plan.canWait = true; plan.addressed = false; plan.partner = "甲";
    plan.lines = {line("骰娘", "要走哪条路？", 0, true), line("丙", "你家网络也掉线了？", 0), line("甲", "走左边。", 1)};
    ASSERT_TRUE(aichat::planTurn(t.cfg, plan, &focus) == aichat::TurnAction::Reply);
    reply = {};
    reply.lines = plan.lines; reply.targets = {1}; reply.direct = false;
    ASSERT_EQ(aichat::generate(t.cfg, reply), std::string("那就走左边的小路。"));
    reply.lines.back().text = "嗯嗯";
    ASSERT_TRUE(aichat::generate(t.cfg, reply).empty());
}

TEST(AiHttpIntegration, VisionFallbackCacheAndConcurrentRequestIsolation) {
    const char* endpoint=std::getenv("DICENEXT_AI_TEST_ENDPOINT");
    if (!endpoint) { std::cout << "(HTTP integration requires tools/test-ai-http.py) "; return; }
    const std::string tag=std::getenv("DICENEXT_AI_TEST_TAG");
    TempConfig t;
    auto makeModel=[&](const char* id) { return json{{"id",id},{"model",id},{"base_url",endpoint},{"vision",true},
        {"thinking","disabled"},{"thinking_protocol","deepseek"},{"max_tokens",4096},{"price_in",2.0},{"price_out",8.0}}; };
    t.cfg.set<json>("dice/ai",{{"enabled",true},{"providers",json::array()},
        {"models",json::array({makeModel("empty"),makeModel("complete")})},
        {"usages",{{"vision",{{"strategy","priority"},{"models",json::array({{{"id","empty"}},{{"id","complete"}}})}}}}},
        {"vision",{{"enabled",true},{"prompt",tag},{"max_tokens",8192},{"timeout_sec",10}}}});
    const auto image=t.root/"fixture.png";
    { std::ofstream out(image,std::ios::binary); out << "\x89PNG\r\n\x1a\n" << tag; }
    const auto cq="[CQ:image,file="+image.generic_string()+"]";
    ASSERT_EQ(aivision::describe(t.cfg,cq),"image-"+tag);
    const auto after=ai::models(t.cfg);
    ASSERT_EQ(after[0].usedTokens,400LL); // failed output still billed
    ASSERT_EQ(after[1].usedTokens,140LL);
    ASSERT_TRUE(after[0].usedCost>0);
    ASSERT_EQ(aivision::describe(t.cfg,cq),"image-"+tag); // cache: no second request
    ASSERT_EQ(ai::models(t.cfg)[0].usedTokens,400LL);
    t.cfg.set<int>("dice/ai/vision/max_tokens",16384); // invalidate cached interpretation
    ASSERT_EQ(aivision::describe(t.cfg,cq),"image-"+tag);
    ASSERT_EQ(ai::models(t.cfg)[0].usedTokens,800LL);
}

TEST(AiUsage, LegacyModelsMergeIntoProvidersAndUsages) {
    json c = legacyAiConfig();
    ASSERT_TRUE(ai::migrateConfig(c));
    ASSERT_EQ(c["providers"].size(), (size_t)2);              // 相同 URL+Key 合并
    for (auto& m : c["models"]) ASSERT_FALSE(m.contains("api_key"));
    ASSERT_EQ(c["models"][0]["provider_id"], c["models"][1]["provider_id"]);
    ASSERT_EQ(c["usages"]["reply"]["models"][0]["id"].get<std::string>(), "b");
    ASSERT_EQ(c["usages"]["polish"]["models"][0]["id"].get<std::string>(), "c");
    ASSERT_TRUE(c["models"][2]["vision"].get<bool>());
    // 嵌入连接 + 模型名 → 一个嵌入模型，沿用 a 的提供商。
    json emb = c["models"][3];
    ASSERT_EQ(emb["kind"].get<std::string>(), "embedding");
    ASSERT_EQ(emb["model"].get<std::string>(), "text-embedding-3-small");
    ASSERT_EQ(emb["provider_id"], c["models"][0]["provider_id"]);
    ASSERT_EQ(c["usages"]["embed"]["models"][0]["id"].get<std::string>(), emb["id"].get<std::string>());
    ASSERT_FALSE(ai::migrateConfig(c));                        // 已迁移不重复处理
    // 解析后模型带回提供商的连接信息。
    auto ms = ai::modelsOf(c);
    ASSERT_EQ(ms[0].baseUrl, std::string("https://api.one.example/v1"));
    ASSERT_EQ(ms[0].apiKey, std::string("k1"));
}

TEST(AiUsage, NormalizeDropsUnknownModelsWrongKindsAndBadStrategies) {
    json models = json::array({{{"id", "x"}, {"kind", "chat"}}, {{"id", "e1"}, {"kind", "embedding"}},
                               {{"id", "e2"}, {"kind", "embedding"}}});
    json in = {{"reply", {{"models", json::array({{{"id", "x"}, {"weight", 500}}, {{"id", "e1"}}, {{"id", "ghost"}}, {{"id", "x"}}})},
                          {"strategy", "nonsense"}}},
               {"embed", {{"models", json::array({"e1", "e2"})}, {"strategy", "random"}}}};
    json out = ai::normalizeUsages(in, models);
    ASSERT_EQ(out["reply"]["models"].size(), (size_t)1);
    ASSERT_EQ(out["reply"]["models"][0]["weight"].get<int>(), 100);
    ASSERT_EQ(out["reply"]["strategy"].get<std::string>(), "balance");
    ASSERT_EQ(out["embed"]["models"].size(), (size_t)1);       // 嵌入只保留一个
    ASSERT_EQ(out["embed"]["strategy"].get<std::string>(), "priority");
    for (auto& d : ai::usageDefs()) ASSERT_TRUE(out.contains(d.key));
}

TEST(AiUsage, StrategiesOrderCandidates) {
    auto make = [](const std::string& id, int w) { ai::Candidate c; c.model.id = id; c.weight = w; return c; };
    std::vector<ai::Candidate> cs = {make("p1", 1), make("p2", 1), make("p3", 1)};
    auto pri = ai::orderByStrategy(cs, "priority", "t-pri");
    ASSERT_EQ(pri[0].id, std::string("p1"));
    ASSERT_EQ(pri[2].id, std::string("p3"));
    // 负载均衡：处理中的请求最少的排第一；空闲时轮流。
    {
        ai::InflightGuard busy1("p1"), busy2("p2");
        ASSERT_EQ(ai::orderByStrategy(cs, "balance", "t-bal")[0].id, std::string("p3"));
    }
    std::map<std::string, int> firsts;
    for (int i = 0; i < 6; ++i) ++firsts[ai::orderByStrategy(cs, "balance", "t-rr")[0].id];
    ASSERT_EQ(firsts.size(), (size_t)3);
    // 分配权重：权重 99:1 时绝大多数排第一的是重的那个。
    std::vector<ai::Candidate> ws = {make("light", 1), make("heavy", 99)};
    int heavy = 0;
    for (int i = 0; i < 400; ++i) if (ai::orderByStrategy(ws, "weight", "t-w")[0].id == "heavy") ++heavy;
    ASSERT_TRUE(heavy > 340);
    // 每种策略都保留全部候选作为失败时的备选。
    for (auto s : {"priority", "random", "weight", "balance"}) ASSERT_EQ(ai::orderByStrategy(cs, s, "t-all").size(), (size_t)3);
}

TEST(AiUsage, UnassignedUsagesFallBackAlongTheChain) {
    TempConfig t;
    json c = legacyAiConfig();
    ai::migrateConfig(c);
    c["usages"]["reply"] = {{"models", json::array({{{"id", "a"}}})}, {"strategy", "priority"}};
    c["usages"]["mood"] = json::object();
    c["usages"]["npc"] = json::object();
    c["usages"]["speech"] = json::object();
    t.cfg.set<json>("dice/ai", c);
    ASSERT_EQ(ai::pick(t.cfg, "mood")[0].id, std::string("a"));        // mood → npc → reply
    ASSERT_EQ(ai::pick(t.cfg, "mood", "c")[0].id, std::string("c"));   // NPC 专属模型排最前
    ASSERT_TRUE(ai::pick(t.cfg, "speech").empty());                     // 语音识别不回退
    for (auto& m : ai::pick(t.cfg, "vision")) ASSERT_TRUE(m.vision);   // 只选支持图片的模型
    ASSERT_EQ(ai::pick(t.cfg, "embed")[0].kind, std::string("embedding"));
    for (auto& m : ai::pick(t.cfg, "reply")) ASSERT_EQ(m.kind, std::string("chat"));
    // 停用提供商 → 其下的模型都不可用。
    c["providers"][0]["enabled"] = false;
    t.cfg.set<json>("dice/ai", c);
    for (auto& m : ai::pick(t.cfg, "reply")) ASSERT_NE(m.id, std::string("a"));
}

TEST(AiUsage, ReasoningIsSeparatedFromTheReply) {
    std::string content = "<think>先算一下</think>答案是 42";
    ASSERT_EQ(ai::takeReasoning(json::object(), content), std::string("先算一下"));
    ASSERT_EQ(content, std::string("答案是 42"));
    std::string plain = "好的";
    ASSERT_EQ(ai::takeReasoning(json{{"reasoning_content", "思考"}}, plain), std::string("思考"));
    ASSERT_EQ(plain, std::string("好的"));
}

TEST(AiVisionSettings, MissingValuesUseCompatibleDefaults) {
    const auto value = aivision::normalizeSettings(json::object());
    ASSERT_FALSE(value.at("pass_url").get<bool>());
    ASSERT_FALSE(value.at("enabled").get<bool>());
    ASSERT_EQ(value.at("max_images").get<int>(), 2);
    ASSERT_FALSE(value.contains("model_id"));   // 模型改由用途分配决定
}

TEST(AiVisionSettings, BothSwitchStatesSurviveRepeatedApiRoundTrips) {
    for (const bool direct : {false, true}) {
        json value = {{"enabled", true},
                      {"prompt", "describe"}, {"max_images", 3}, {"pass_url", direct}};
        const auto expected = aivision::normalizeSettings(value);
        for (int i = 0; i < 5; ++i) value = aivision::normalizeSettings(value);
        ASSERT_TRUE(value == expected);
    }
}

TEST(AiVisionSettings, OlderClientCannotReenableExplicitlyDisabledDirectUrls) {
    const json previous = {{"pass_url", false}};
    const auto value = aivision::normalizeSettings({{"enabled", true}}, previous);
    ASSERT_FALSE(value.at("pass_url").get<bool>());
    ASSERT_FALSE(aivision::normalizeSettings({{"pass_url", true}}, previous).at("pass_url").get<bool>());
}

TEST(AiVisionSettings, ImageLimitsRemainBoundedAndWrongBooleanTypesAreRejected) {
    ASSERT_EQ(aivision::normalizeSettings({{"max_images", -2}}).at("max_images").get<int>(), 1);
    ASSERT_EQ(aivision::normalizeSettings({{"max_images", 50}}).at("max_images").get<int>(), 4);
    for (const json wrong : {json("false"), json(0), json(nullptr)}) {
        bool rejected = false;
        try { (void)aivision::normalizeSettings({{"enabled", wrong}}); }
        catch (const json::type_error&) { rejected = true; }
        ASSERT_TRUE(rejected);
    }
}

TEST(AiVisionSettings, DisabledDirectUrlsSurviveSaveAndRestart) {
    namespace fs = std::filesystem;
    const auto root = fs::temp_directory_path() / ("dnx-ai-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    struct Cleanup { fs::path root; ~Cleanup() { std::error_code ec; fs::remove_all(root, ec); } } cleanup{root};
    ConfigManager cfg(root.string());
    ASSERT_TRUE(cfg.load());
    cfg.set<json>("dice/ai/vision", aivision::normalizeSettings({{"pass_url", false}, {"enabled", true}}));
    ASSERT_TRUE(cfg.save());
    ConfigManager restarted(root.string());
    ASSERT_TRUE(restarted.load());
    const auto loaded = aivision::normalizeSettings(restarted.get<json>("dice/ai/vision"));
    ASSERT_FALSE(loaded.at("pass_url").get<bool>());
    restarted.set<json>("dice/ai/vision", aivision::normalizeSettings({{"enabled", false}}, loaded));
    ASSERT_TRUE(restarted.save());
    ASSERT_TRUE(cfg.reload());
    ASSERT_FALSE(cfg.get<bool>("dice/ai/vision/pass_url", true));
}

TEST(AiSettings, PartialSwitchPreservesOtherFieldsAndExplicitFalse) {
    json old = {{"enabled", true}, {"providers", json::array({{{"id", "p1"}, {"api_key", "private"}}})},
        {"chat", {{"enabled", true}, {"prompt", "keep me"}}}, {"memory", {{"short", {{"enabled", true}, {"rounds", 30}}}}}};
    auto next = ai::mergeSettings(old, {{"chat", {{"enabled", false}}}});
    ASSERT_FALSE(next["chat"]["enabled"].get<bool>());
    ASSERT_EQ(next["chat"]["prompt"].get<std::string>(), "keep me");
    ASSERT_TRUE(next["providers"] == old["providers"]);
    next = ai::mergeSettings(next, {{"memory", {{"short", {{"enabled", false}}}}}});
    ASSERT_FALSE(next["memory"]["short"]["enabled"].get<bool>());
    ASSERT_EQ(next["memory"]["short"]["rounds"].get<int>(), 30);
}
TEST(AiVisionSettings, LimitsAndImageIdentity) {
    ASSERT_EQ(aivision::normalizeSettings({})["max_image_kb"].get<int>(), 1024);
    ASSERT_EQ(aivision::normalizeSettings({{"max_image_kb", -1}})["max_image_kb"].get<int>(), 1);
    ASSERT_EQ(aivision::normalizeSettings({{"max_image_kb", 99999}})["max_image_kb"].get<int>(), 8192);
    ASSERT_NE(aivision::visionCacheKey({"https://image.example/download?file=1"}), aivision::visionCacheKey({"https://image.example/download?file=2"}));
    ASSERT_NE(aivision::visionCacheKey({"a|b", "c"}), aivision::visionCacheKey({"a", "b|c"}));
    ASSERT_EQ(aivision::visionCacheKey({"same"}), aivision::visionCacheKey({"same"}));
}
TEST(AiVisionSettings, DetectsMimeFromBytesAndSkipsOversizedFiles) {
    TempConfig temp;
    const auto path = temp.root / "picture.tmp";
    { std::ofstream out(path, std::ios::binary); out << "GIF89a" << std::string(1024, 'x'); }
    std::string error;
    ASSERT_TRUE(aivision::fileToDataUrl(path.string(), 2048, &error).rfind("data:image/gif;base64,", 0) == 0);
    ASSERT_TRUE(aivision::fileToDataUrl(path.string(), 1024, &error).empty());
    ASSERT_FALSE(error.empty());
    { std::ofstream out(path, std::ios::binary); out << "<html>expired image</html>"; }
    ASSERT_TRUE(aivision::fileToDataUrl(path.string(), 2048, &error).empty());
}
TEST(AiSettings, ClaudeDoesNotReceiveConflictingSamplingOptions) {
    json body = {{"temperature", 0.7}, {"top_p", 1}, {"model", "claude"}};
    ai::applyProviderRequestCompatibility("https://api.anthropic.com/v1", body);
    ASSERT_FALSE(body.contains("temperature")); ASSERT_FALSE(body.contains("top_p"));
    ASSERT_EQ(body["model"].get<std::string>(), "claude");
}

TEST(AiSettings, ImagePayloadNeverAppearsInDebugMessages) {
    json messages = json::array({{{"role", "user"}, {"content", json::array({
        {{"type", "image_url"}, {"image_url", {{"url", "data:image/png;base64,PRIVATE_IMAGE_BYTES"}}}},
        {{"type", "text"}, {"text", "What is in this image?"}}
    })}}});
    auto printed = ai::formatMessages(messages);
    ASSERT_TRUE(printed.find("PRIVATE_IMAGE_BYTES") == std::string::npos);
    ASSERT_TRUE(printed.find("What is in this image?") != std::string::npos);
}
