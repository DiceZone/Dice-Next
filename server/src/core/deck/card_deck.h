#pragma once
// ─── Dice!Next — Card deck (牌堆) ────────────────────────────
// Compatible with the original Dice! deck format:
//   name → [cards];  card may contain
//     {牌堆}   draw from a sub-deck WITHOUT replacement (depletes)
//     {%牌堆}  draw from a sub-deck WITH replacement
//     [骰子表达式]  rolled and substituted
//     ::N::card   weighted entry (weight N)
//     \{ \[       escaped literals
// Decks are loaded from JSON files ({"name": ["card", ...], ...}) plus a
// small built-in set.

#include <string>
#include <vector>
#include <unordered_map>
#include <optional>
#include <functional>
#include <random>
#include <mutex>
#include <memory>
#include "../../common/safe_template.h"
#include "deck_document.h"

namespace dice {

class CardDeck {
    using Deck = std::vector<std::string>;
    using DeckMap = std::unordered_map<std::string, Deck>;
    using TempMap = std::unordered_map<std::string, Deck>;
    // Deck names are case-sensitive, as in Dice! and SealDice: one file may hold
    // both 「赛赛DIY」 and 「赛赛diy」. An exact name always wins; only a name that
    // matches no deck exactly falls back to a case-insensitive match, so decks
    // written with the wrong case keep working. Several case variants resolve
    // to the byte-wise smallest name, independent of file load order.
    struct Catalog {
        DeckMap decks;
        std::unordered_map<std::string, std::string> folded;  // lower(name) → name
        std::unordered_map<std::string, bool> unlisted;       // 文件用 _export / _keys 排除在列表外的牌堆
        void put(const std::string& name, Deck cards);
        std::optional<std::string> key(const std::string& name) const;
        const Deck* find(const std::string& name) const;
    };
public:
    CardDeck();

    /// Inject a dice evaluator for [expr] substitution (returns the rolled total).
    void setDiceEval(std::function<long long(const std::string&)> fn) { diceEval_ = std::move(fn); }

    /// Inject a help-doc lookup: {词条} 引用若不是牌堆名，则查帮助词条并展开其内容
    /// （溯洄/OneDice 引用语义）。返回 nullopt 表示无此词条。
    void setHelpLookup(std::function<std::optional<std::string>(const std::string&)> fn) { helpLookup_ = std::move(fn); }

    /// 把任意文本里的 {引用}/[骰子] 展开（供 .help 词条内容复用同一套展开语义）。
    std::string expandText(const std::string& text);

    /// Load all deck files (JSON, YAML, TOML) from a directory. Returns number of decks loaded.
    int loadDir(const std::string& dir);

    /// Re-scan the given directories from scratch: drop all file decks, re-seed the
    /// built-ins, then reload every dir. Reflects manually added/edited/removed files
    /// (the WebUI「重载」button). Thread-safe.
    void reload(const std::vector<std::string>& dirs);

    bool has(const std::string& name) const;
    // A snapshot for explicitly creating a Session-owned deck. Never expose a
    // mutable reference to the shared/public source or its transient draw pool.
    std::optional<std::vector<std::string>> entries(const std::string& name) const;
    /// @p listedOnly 时省略 `_` 开头的名字，以及文件没有列出的牌堆。
    std::vector<std::string> deckNames(bool listedOnly = false) const;
    /// 名字对应的实际牌堆名（大小写不同时仍能找到）。
    std::optional<std::string> key(const std::string& name) const;
    size_t deckCount() const;

    struct SourceInfo {
        std::string filename;
        bool bundled = false;
    };

    /// Get the source file and whether it belongs to the read-only release.
    /// nullopt means the emergency in-process fallback rather than a file.
    std::optional<SourceInfo> getSourceInfo(const std::string& name) const;

    /// 牌堆文件里写明的标题、作者、版本与简介。
    deck_files::DeckFileInfo fileInfo(const SourceInfo& source) const;

    /// Backward-compatible filename-only accessor.
    std::string getSourceFile(const std::string& name) const;

    /// Draw one (fully expanded) card from the named deck. nullopt if no such deck.
    std::optional<std::string> drawFromDeck(const std::string& name);
    /// Draw up to @p count different cards, like taking them from one shuffled
    /// deck: a `::N::card` can come up N times. Shorter when the deck runs out.
    std::optional<std::vector<std::string>> drawCards(const std::string& name, int count);

    // One authored reply shares depletion state across its legacy references.
    // Keeping the context local prevents state leaking between users/messages.
    struct ReferenceContext {
        TempMap decks;
        safe_template::Budget budget;
        std::shared_ptr<const Catalog> catalog;
    };
    std::string expandReference(const std::string& token, ReferenceContext& context);

private:
    static std::string lower(const std::string& s);
    const Deck* find(const std::string& name) const;
    void seedBuiltins();                       // caller holds mutex_ / construction
    int  loadDirLocked(const std::string& dir, bool bundled);  // caller holds mutex_

    /// Expand {…} references and [dice] in @p expr (recursive, depleting tempMap).
    void prepare(ReferenceContext& context) const;
    std::string expand(const std::string& expr, ReferenceContext& context, unsigned depth);
    /// Weighted random pick from @p deck; if !back, deplete the chosen entry.
    std::string drawCard(Deck& deck, bool back, ReferenceContext& context, unsigned depth);
    /// Draw from a deck that is not depleted (put-back draws, one-off draws).
    std::string drawShared(const Deck& deck, ReferenceContext& context, unsigned depth);
    /// Weight and start of the card text; `::[1d4]::card` rolls its weight.
    struct Weight { long long count = 1; size_t text = 0; };
    Weight cardWeight(const std::string& card, ReferenceContext& context, unsigned depth);
    bool pickCard(const Deck& deck, size_t& idx, Weight& weight, ReferenceContext& context, unsigned depth);

    // Copy-on-write snapshots keep an entire render on one catalogue version,
    // without holding a deck mutex across host callbacks or template expansion.
    std::shared_ptr<Catalog> decks_ = std::make_shared<Catalog>();
    std::unordered_map<std::string, SourceInfo> sourceFiles_;  // deck name → source
    std::unordered_map<std::string, deck_files::DeckFileInfo> fileInfo_[2];  // [bundled] 文件名 → 信息
    std::function<long long(const std::string&)> diceEval_;
    std::function<std::optional<std::string>(const std::string&)> helpLookup_;
    std::mt19937_64 rng_;
    mutable std::mutex mutex_;
};

}  // namespace dice
