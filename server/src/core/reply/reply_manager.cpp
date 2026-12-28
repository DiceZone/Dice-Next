#include "reply_manager.h"
#include "../../common/logger.h"
#include "../../common/utils.h"
#include "../../common/weighted_reply.h"
#include "reply_definition.h"
#include "reply_channel_scope.h"

#include <algorithm>
#include <ctime>
#include <random>

namespace dice {

// Fill a rule's conditions/results vectors from its stored JSON, falling back to
// the legacy single match_content/reply_content when the JSON is absent/empty.
static void normalizeRule(ReplyRule& rule, const std::string& conditionsJson,
                          const std::string& logic, const std::string& resultsJson) {
    rule.conditions.clear();
    rule.results.clear();
    rule.resultWeights.clear();
    rule.legacyReferences = false;
    rule.sealTemplate = false;
    rule.logic = (logic == "and") ? "and" : "or";
    try {
        if (!conditionsJson.empty()) {
            json arr = json::parse(conditionsJson);
            if (arr.is_array())
                for (auto& c : arr) {
                    ReplyCondition cond;
                    cond.type = matchTypeFromString(c.value("type", std::string("keyword")));
                    cond.content = c.value("content", std::string());
                    if (!cond.content.empty()) rule.conditions.push_back(cond);
                }
        }
    } catch (...) {}
    try {
        if (!resultsJson.empty()) {
            json arr = json::parse(resultsJson);
            reply_definition::decodeResults(arr, rule.results, rule.resultWeights);
            rule.legacyReferences = reply_definition::legacyReferences(arr);
            rule.sealTemplate = reply_definition::sealTemplate(arr);
        }
    } catch (...) {}
    // Legacy fallbacks + keep the back-compat scalar fields aligned to [0].
    if (rule.conditions.empty()) rule.conditions.push_back({rule.matchType, rule.matchContent});
    else { rule.matchType = rule.conditions[0].type; rule.matchContent = rule.conditions[0].content; }
    if (rule.results.empty()) {
        reply_definition::decodeResults(json::array({rule.replyContent}), rule.results, rule.resultWeights);
    }
    if (!rule.results.empty()) rule.replyContent = rule.results[0];
}

static ReplyRule ruleFromRow(const ReplyRuleRow& row) {
    ReplyRule rule;
    rule.id             = row.id;
    rule.matchType      = static_cast<MatchType>(row.matchType);
    rule.matchContent   = row.matchContent;
    rule.replyContent   = row.replyContent;
    rule.enabled        = row.enabled;
    rule.priority       = row.priority;
    rule.createdAt      = row.createdAt;
    rule.updatedAt      = row.updatedAt;
    rule.prob           = row.prob;
    rule.cooldownSec    = row.cooldownSec;
    rule.scopeMode      = row.scopeMode;
    rule.scopeIds       = row.scopeIds;
    rule.cooldownNotice = row.cooldownNotice;
    rule.dayLimit       = row.dayLimit;
    rule.dayLimitNotice = row.dayLimitNotice;
    rule.scopeUsersMode = row.scopeUsersMode;
    rule.scopeUsers     = row.scopeUsers;
    rule.channelScope   = row.channelScope;
    rule.channelTarget  = row.channelTarget;
    normalizeRule(rule, row.conditions, row.logic, row.results);
    return rule;
}

// Normalize the legacy scalar representation to the same semantic shape used
// after a database round-trip. IDs and timestamps are deliberately excluded:
// two rows that only differ in storage metadata are the same reply rule.
static ReplyRule canonicalRule(ReplyRule rule) {
    if (rule.conditions.empty()) rule.conditions.push_back({rule.matchType, rule.matchContent});
    if (!rule.conditions.empty()) {
        rule.matchType = rule.conditions.front().type;
        rule.matchContent = rule.conditions.front().content;
    }
    rule.logic = rule.logic == "and" ? "and" : "or";

    if (rule.results.empty() && !rule.replyContent.empty()) rule.results.push_back(rule.replyContent);
    if (rule.resultWeights.size() != rule.results.size()) {
        std::vector<std::string> texts;
        std::vector<int> weights;
        texts.reserve(rule.results.size());
        weights.reserve(rule.results.size());
        for (const auto& value : rule.results) {
            if (value.empty()) continue;
            const auto parsed = weighted_reply::parse(value);
            texts.emplace_back(parsed.text);
            weights.push_back(static_cast<int>(parsed.weight));
        }
        rule.results = std::move(texts);
        rule.resultWeights = std::move(weights);
    }
    rule.replyContent = rule.results.empty() ? std::string() : rule.results.front();
    return rule;
}

static std::string semanticFingerprint(const ReplyRule& source) {
    const auto rule = canonicalRule(source);
    json conditions = json::array();
    for (const auto& condition : rule.conditions) {
        conditions.push_back({
            {"type", static_cast<int>(condition.type)},
            {"content", condition.content},
        });
    }
    return json{
        {"conditions", std::move(conditions)},
        {"logic", rule.logic},
        {"results", rule.results},
        {"resultWeights", rule.resultWeights},
        {"legacyReferences", rule.legacyReferences},
        {"sealTemplate", rule.sealTemplate},
        {"enabled", rule.enabled},
        {"priority", rule.priority},
        {"prob", rule.prob},
        {"cooldownSec", rule.cooldownSec},
        {"scopeMode", rule.scopeMode},
        {"scopeIds", rule.scopeIds},
        {"cooldownNotice", rule.cooldownNotice},
        {"dayLimit", rule.dayLimit},
        {"dayLimitNotice", rule.dayLimitNotice},
        {"scopeUsersMode", rule.scopeUsersMode},
        {"scopeUsers", rule.scopeUsers},
        {"channelScope", rule.channelScope},
        {"channelTarget", rule.channelTarget},
    }.dump();
}

// Serialize a rule's conditions/results into the row's JSON columns, keeping the
// legacy scalar columns pointed at the first condition/result.
static void serializeRule(const ReplyRule& rule, ReplyRuleRow& row) {
    row.channelScope = rule.channelScope;
    row.channelTarget = rule.channelTarget;
    if (rule.conditions.size() > 1) {
        json arr = json::array();
        for (const auto& c : rule.conditions)
            arr.push_back({{"type", matchTypeToString(c.type)}, {"content", c.content}});
        row.conditions = arr.dump();
    } else row.conditions = "";   // single → use legacy column only
    row.logic = (rule.logic == "and") ? "and" : "or";
    if ((rule.resultWeights.size() == rule.results.size() || rule.legacyReferences || rule.sealTemplate) && !rule.results.empty()) {
        json a = json::array();
        for (size_t i = 0; i < rule.results.size(); ++i) {
            const auto parsed = weighted_reply::parse(rule.results[i]);
            const bool formal = rule.resultWeights.size() == rule.results.size();
            json value = {{"text", formal ? rule.results[i] : std::string(parsed.text)},
                          {"weight", formal ? rule.resultWeights[i] : static_cast<int>(parsed.weight)}};
            if (rule.legacyReferences) value["legacyReferences"] = true;
            if (rule.sealTemplate) value["sealTemplate"] = true;
            a.push_back(std::move(value));
        }
        row.results = a.dump();
    } else if (rule.results.size() > 1) { json a = rule.results; row.results = a.dump(); }
    else row.results = "";
    // back-compat scalars
    if (!rule.conditions.empty()) {
        row.matchType = static_cast<int>(rule.conditions[0].type);
        row.matchContent = rule.conditions[0].content;
    } else { row.matchType = static_cast<int>(rule.matchType); row.matchContent = rule.matchContent; }
    row.replyContent = rule.results.empty() ? rule.replyContent : rule.results[0];
}

// ═══════════════════════════════════════════════════════════════
// Constructor
// ═══════════════════════════════════════════════════════════════

ReplyManager::ReplyManager(Database& db, ConfigManager& configMgr)
    : db_(db)
    , configMgr_(configMgr) {

    loadRules();

    // Register hot-reload callback
    configMgr_.onConfigChanged([this]() {
        DICE_LOG_INFO("配置已变更，重新读取高级回复规则。");
        loadRules();
    });

    DICE_LOG_INFO("高级回复已初始化，共 {} 条规则。", snapshot()->size());
}

// ═══════════════════════════════════════════════════════════════
// CRUD
// ═══════════════════════════════════════════════════════════════

void ReplyManager::loadRules() {
    auto* storage = db_.getStorage();
    if (!storage) {
        DICE_LOG_WARN("数据库未打开，无法读取高级回复规则。");
        return;
    }

    try {
        auto rows = storage->get_all<ReplyRuleRow>(orm::order_by(&ReplyRuleRow::id));

        // 在本地建好完整列表再整体换指针——正在遍历旧快照的消息线程不受影响。
        auto next = std::make_shared<std::vector<ReplyRule>>();
        next->reserve(rows.size());

        std::map<std::string, int> fingerprints;
        std::vector<int> duplicateIds;
        for (const auto& row : rows) {
            auto rule = ruleFromRow(row);
            const auto [_, inserted] = fingerprints.emplace(semanticFingerprint(rule), rule.id);
            if (!inserted) {
                duplicateIds.push_back(rule.id);
                continue;
            }
            next->push_back(std::move(rule));
        }

        // Historical builds allowed repeated imports to create identical rows.
        // Keep the oldest id and remove only exact semantic duplicates.
        if (!duplicateIds.empty()) {
            try {
                storage->transaction([&] {
                    for (const int id : duplicateIds) {
                        storage->remove_all<ReplyRuleRow>(
                            orm::where(orm::c(&ReplyRuleRow::id) == id));
                    }
                    return true;
                });
                DICE_LOG_WARN("已清理 {} 条完全重复的高级回复规则。", duplicateIds.size());
            } catch (const std::exception& e) {
                // Runtime matching still uses the de-duplicated snapshot. Retry
                // persistent cleanup on the next reload rather than failing all rules.
                DICE_LOG_WARN("重复回复规则清理未完成：{}", e.what());
            }
        }

        // 匹配模式特异度（同优先级时精确的先赢，对齐原版 Match→Prefix→Search→Regex
        // 的隐式次序；否则一条高分的「包含」规则会盖过明明写了完全匹配的规则）。
        auto specRank = [](const ReplyRule& r) {
            auto rank = [](MatchType t) {
                switch (t) {
                    case MatchType::kKeyword: return 0;
                    case MatchType::kPrefix:
                    case MatchType::kSuffix:  return 1;
                    case MatchType::kSearch:  return 2;
                    default:                  return 3;
                }
            };
            int best = 3;
            for (const auto& c : r.conditions) best = (std::min)(best, rank(c.type));
            return best;
        };
        // Sort by priority desc, then specificity, then id asc
        std::sort(next->begin(), next->end(),
            [&specRank](const ReplyRule& a, const ReplyRule& b) {
                if (a.priority != b.priority) return a.priority > b.priority;
                const int ca = reply_channel_scope::rank(a.channelScope), cb = reply_channel_scope::rank(b.channelScope);
                if (ca != cb) return ca < cb;
                int sa = specRank(a), sb = specRank(b);
                if (sa != sb) return sa < sb;
                return a.id < b.id;
            });

        DICE_LOG_DEBUG("已读取 {} 条高级回复规则。", next->size());
        std::lock_guard<std::mutex> lock(rulesMutex_);
        rules_ = std::move(next);
    } catch (const std::exception& e) {
        DICE_LOG_ERROR("高级回复规则读取失败：{}", e.what());
    }
}

int ReplyManager::addRule(const ReplyRule& rule, bool* deduplicated) {
    if (deduplicated) *deduplicated = false;
    if (!reply_channel_scope::validate(rule.channelScope, rule.channelTarget).empty()) return -1;
    auto* storage = db_.getStorage();
    if (!storage) {
        DICE_LOG_ERROR("数据库未打开，本次回复规则操作未执行。");
        return -1;
    }

    try {
        const auto fingerprint = semanticFingerprint(rule);
        for (const auto& existing : *snapshot()) {
            if (semanticFingerprint(existing) != fingerprint) continue;
            if (deduplicated) *deduplicated = true;
            DICE_LOG_INFO("相同回复规则已存在，沿用规则 #{}，没有重复新增。", existing.id);
            return existing.id;
        }

        ReplyRuleRow row;
        row.matchType    = static_cast<int>(rule.matchType);
        row.matchContent = rule.matchContent;
        row.replyContent = rule.replyContent;
        row.enabled      = rule.enabled;
        row.priority     = rule.priority;
        row.createdAt    = utils::nowIso8601();
        row.updatedAt    = row.createdAt;
        row.prob         = rule.prob;
        row.cooldownSec  = rule.cooldownSec;
        row.scopeMode    = rule.scopeMode;
        row.scopeIds     = rule.scopeIds;
        row.cooldownNotice = rule.cooldownNotice;
        row.dayLimit       = rule.dayLimit;
        row.dayLimitNotice = rule.dayLimitNotice;
        row.scopeUsersMode = rule.scopeUsersMode;
        row.scopeUsers     = rule.scopeUsers;
        serializeRule(rule, row);

        int newId = static_cast<int>(storage->insert(row));

        // Reload to keep cache consistent
        loadRules();

        DICE_LOG_INFO("已新增高级回复规则 #{}。", newId);
        return newId;
    } catch (const std::exception& e) {
        DICE_LOG_ERROR("新增高级回复规则失败：{}", e.what());
        return -1;
    }
}

bool ReplyManager::updateRule(int id, const ReplyRule& rule, bool* deduplicated) {
    if (deduplicated) *deduplicated = false;
    if (!reply_channel_scope::validate(rule.channelScope, rule.channelTarget).empty()) return false;
    auto* storage = db_.getStorage();
    if (!storage) {
        DICE_LOG_ERROR("数据库未打开，本次回复规则操作未执行。");
        return false;
    }

    try {
        auto rows = storage->get_all<ReplyRuleRow>(
            orm::where(orm::c(&ReplyRuleRow::id) == id)
        );

        if (rows.empty()) {
            DICE_LOG_WARN("待修改的高级回复规则 #{} 不存在，没有保存修改。", id);
            return false;
        }

        ReplyRuleRow row = rows[0];
        row.matchType    = static_cast<int>(rule.matchType);
        row.matchContent = rule.matchContent;
        row.replyContent = rule.replyContent;
        row.enabled      = rule.enabled;
        row.priority     = rule.priority;
        row.updatedAt    = utils::nowIso8601();
        row.prob         = rule.prob;
        row.cooldownSec  = rule.cooldownSec;
        row.scopeMode    = rule.scopeMode;
        row.scopeIds     = rule.scopeIds;
        row.cooldownNotice = rule.cooldownNotice;
        row.dayLimit       = rule.dayLimit;
        row.dayLimitNotice = rule.dayLimitNotice;
        row.scopeUsersMode = rule.scopeUsersMode;
        row.scopeUsers     = rule.scopeUsers;
        serializeRule(rule, row);

        const auto targetFingerprint = semanticFingerprint(rule);
        std::vector<int> duplicateIds;
        for (const auto& candidate : storage->get_all<ReplyRuleRow>()) {
            if (candidate.id == id) continue;
            if (semanticFingerprint(ruleFromRow(candidate)) == targetFingerprint)
                duplicateIds.push_back(candidate.id);
        }

        storage->transaction([&] {
            storage->update(row);
            for (const int duplicateId : duplicateIds) {
                storage->remove_all<ReplyRuleRow>(
                    orm::where(orm::c(&ReplyRuleRow::id) == duplicateId));
            }
            return true;
        });
        if (!duplicateIds.empty()) {
            if (deduplicated) *deduplicated = true;
            DICE_LOG_INFO("已将 {} 条重复回复合并至规则 #{}。", duplicateIds.size(), id);
        }

        // Reload to keep cache consistent
        loadRules();

        DICE_LOG_INFO("已更新高级回复规则 #{}。", id);
        return true;
    } catch (const std::exception& e) {
        DICE_LOG_ERROR("高级回复规则 #{} 修改失败：{}", id, e.what());
        return false;
    }
}

bool ReplyManager::deleteRule(int id) {
    auto* storage = db_.getStorage();
    if (!storage) {
        DICE_LOG_ERROR("数据库未打开，本次回复规则操作未执行。");
        return false;
    }

    try {
        storage->remove_all<ReplyRuleRow>(
            orm::where(orm::c(&ReplyRuleRow::id) == id)
        );

        // Reload to keep cache consistent
        loadRules();

        DICE_LOG_INFO("已删除高级回复规则 #{}。", id);
        return true;
    } catch (const std::exception& e) {
        DICE_LOG_ERROR("高级回复规则 #{} 删除失败：{}", id, e.what());
        return false;
    }
}

// ═══════════════════════════════════════════════════════════════
// Matching
// ═══════════════════════════════════════════════════════════════

bool ReplyManager::csvHas(const std::string& csv, const std::string& id) {
    if (csv.empty() || id.empty()) return false;
    size_t pos = 0;
    while (pos <= csv.size()) {
        size_t comma = csv.find(',', pos);
        std::string item = csv.substr(pos,
            comma == std::string::npos ? std::string::npos : comma - pos);
        size_t b = item.find_first_not_of(" \t");
        size_t e = item.find_last_not_of(" \t");
        if (b != std::string::npos && item.substr(b, e - b + 1) == id) return true;
        if (comma == std::string::npos) break;
        pos = comma + 1;
    }
    return false;
}

bool ReplyManager::scopeAllows(const ReplyRule& rule, const ReplyCtx& ctx) {
    if (!reply_channel_scope::allows(rule.channelScope, rule.channelTarget, ctx.platform, ctx.adapterId)) return false;
    if (rule.scopeMode.empty() || rule.scopeIds.empty()) return true;
    // 私聊不在任何群名单里：allow 名单 → 不触发；deny 名单 → 放行。
    const bool inList = !ctx.groupId.empty() && csvHas(rule.scopeIds, ctx.groupId);
    if (rule.scopeMode == "allow") return inList;
    if (rule.scopeMode == "deny")  return !inList;
    return true;
}

bool ReplyManager::userAllows(const ReplyRule& rule, const ReplyCtx& ctx) {
    if (rule.scopeUsersMode.empty() || rule.scopeUsers.empty()) return true;
    const bool inList = csvHas(rule.scopeUsers, ctx.userId);
    if (rule.scopeUsersMode == "allow") return inList;
    if (rule.scopeUsersMode == "deny")  return !inList;
    return true;
}

ReplyPick ReplyManager::pickReply(const std::string& msg, const ReplyCtx& ctx, bool commit) {
    return pickCandidates(matchMessage(msg, ctx), ctx, commit);
}

std::vector<ReplyRule> ReplyManager::matchMessage(const std::string& msg, const ReplyCtx& ctx) const {
    auto candidates = matchMessage(msg);
    candidates.erase(std::remove_if(candidates.begin(), candidates.end(), [&](const ReplyRule& rule) {
        return !reply_channel_scope::allows(rule.channelScope, rule.channelTarget, ctx.platform, ctx.adapterId);
    }), candidates.end());
    return candidates;
}

ReplyPick ReplyManager::pickEventReply(const ReplyRule& rule, const ReplyCtx& ctx,
                                     const std::string& eventKey, bool commit) {
    if (!rule.enabled) return {};
    return pickCandidates({rule}, ctx, commit, eventKey);
}

ReplyPick ReplyManager::pickCandidates(std::vector<ReplyRule> matches, const ReplyCtx& ctx,
                                     bool commit, const std::string& eventKey) {
    ReplyPick pick;
    if (matches.empty()) return pick;

    const int64_t now = static_cast<int64_t>(std::time(nullptr));
    static thread_local std::mt19937 probGen(std::random_device{}());
    // 日计数所属日期（配置时区）；跨天清空整表。
    const std::string ymd = utils::formatTimeInTimezone(std::time(nullptr), "%Y-%m-%d");

    for (auto& r : matches) {
        if (!scopeAllows(r, ctx)) { pick.skipped.push_back({r.id, "scope"}); continue; }
        if (!userAllows(r, ctx))  { pick.skipped.push_back({r.id, "scope"}); continue; }
        const std::string key = eventKey + std::to_string(r.id) + "|" + ctx.platform + "|"
            + ctx.adapterId + "|"
            + (ctx.groupId.empty() ? ("u" + ctx.userId) : ("g" + ctx.groupId));
        // 冷却：冷却中 → 有提示语则回提示语（原版 cd@echo），否则沉默让下条接话。
        if (r.cooldownSec > 0) {
            std::lock_guard<std::mutex> lock(cooldownMutex_);
            auto it = cooldownAt_.find(key);
            if (it != cooldownAt_.end() && now - it->second < r.cooldownSec) {
                pick.skipped.push_back({r.id, "cooldown"});
                if (!r.cooldownNotice.empty()) { pick.notice = r.cooldownNotice; pick.noticeRuleId = r.id; pick.noticeLegacyReferences = r.legacyReferences; pick.noticeSealTemplate = r.sealTemplate; return pick; }
                continue;
            }
        }
        // 每日上限（按 规则×窗口，原版 today 默认 Chat 维度）：同冷却的提示语语义。
        if (r.dayLimit > 0) {
            std::lock_guard<std::mutex> lock(cooldownMutex_);
            if (dayCountDate_ != ymd) { dayCount_.clear(); dayCountDate_ = ymd; }
            auto it = dayCount_.find(key);
            if (it != dayCount_.end() && it->second >= r.dayLimit) {
                pick.skipped.push_back({r.id, "daylimit"});
                if (!r.dayLimitNotice.empty()) { pick.notice = r.dayLimitNotice; pick.noticeRuleId = r.id; pick.noticeLegacyReferences = r.legacyReferences; pick.noticeSealTemplate = r.sealTemplate; return pick; }
                continue;
            }
        }
        if (commit && r.prob < 100) {
            // 概率不命中 → 本条不回，也不落到低优先级规则上（抽签失败就是
            // 这条规则「这次不说话」，而不是换别的规则说）。冷却/日限不消耗。
            if (std::uniform_int_distribution<int>(0, 99)(probGen) >= (std::max)(0, r.prob)) {
                pick.skipped.push_back({r.id, "prob"});
                return pick;
            }
        }
        if (commit) {
            std::lock_guard<std::mutex> lock(cooldownMutex_);
            if (r.cooldownSec > 0) cooldownAt_[key] = now;   // 真正要回了才开始计冷却
            if (r.dayLimit > 0) {
                if (dayCountDate_ != ymd) { dayCount_.clear(); dayCountDate_ = ymd; }
                ++dayCount_[key];
            }
        }
        pick.rule = std::move(r);
        return pick;
    }
    return pick;
}

std::vector<ReplyRule> ReplyManager::matchMessage(const std::string& msg) const {
    std::vector<ReplyRule> matched;
    if (msg.empty()) return matched;

    auto snap = snapshot();
    for (const auto& rule : *snap) {
        if (!rule.enabled) continue;

        // Evaluate all conditions with the rule's logic (AND = every condition
        // must match; OR = any). Single-condition rules behave as before.
        bool isAnd = (rule.logic == "and");
        const auto restriction = [](const ReplyCondition& c) { return ReplyMatcher::isRestriction(c.type); };
        if (std::any_of(rule.conditions.begin(), rule.conditions.end(), [&](const auto& c) { return restriction(c) && !matcher_.match(msg, c.content, c.type); })) continue;
        // AND starts true (all), OR starts false (any)
        bool ok = isAnd || std::all_of(rule.conditions.begin(), rule.conditions.end(), restriction);
        const ReplyCondition* hit = nullptr;   // the condition that drives {$N} capture groups
        for (const auto& c : rule.conditions) {
            if (restriction(c)) continue;
            bool m = matcher_.match(msg, c.content, c.type);
            if (isAnd) {
                if (!m) { ok = false; break; }
                // AND: all match; prefer a regex condition for capture groups, else first.
                if (!hit || (c.type == MatchType::kRegex && hit->type != MatchType::kRegex)) hit = &c;
            } else {
                if (m) { ok = true; hit = &c; break; }   // OR: the condition that triggered
            }
        }
        if (ok && !rule.conditions.empty()) {
            ReplyRule r = rule;
            // Render capture groups ({$1}…) from the condition that actually matched,
            // not always conditions[0] — fixes OR rules where a later regex triggered.
            if (hit) { r.matchContent = hit->content; r.matchType = hit->type; }
            matched.push_back(std::move(r));
        }
    }

    // Already sorted by loadRules (priority desc, id asc)
    DICE_LOG_DEBUG("本次消息命中 {} / {} 条候选回复规则；输入长度 {} 字节。",
        matched.size(), snap->size(), msg.size());

    return matched;
}

// ═══════════════════════════════════════════════════════════════
// Queries
// ═══════════════════════════════════════════════════════════════

std::string ReplyManager::pickResult(const ReplyRule& rule) const {
    if (rule.results.empty()) return rule.replyContent;
    if (rule.resultWeights.size() == rule.results.size()) {
        if (!reply_definition::validateWeights(rule).empty()) return {};
        uint64_t total = 0;
        for (int weight : rule.resultWeights) total += weight;
        static thread_local std::mt19937_64 random(std::random_device{}());
        auto ticket = std::uniform_int_distribution<uint64_t>(0, total - 1)(random);
        for (size_t i = 0; i < rule.results.size(); ++i) {
            if (ticket < static_cast<uint64_t>(rule.resultWeights[i])) return rule.results[i];
            ticket -= rule.resultWeights[i];
        }
        return {};
    }
    return weighted_reply::pick(rule.results);
}

}  // namespace dice
