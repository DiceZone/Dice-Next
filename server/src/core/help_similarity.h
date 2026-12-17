#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dice::help_similarity {

struct Match {
    std::string key;
    int score;
};
inline constexpr int autoRedirect = 76;
inline constexpr size_t limit = 5;

using Word = std::string_view;
using Pair = std::pair<Word, Word>;
struct Terms {
    std::vector<Word> words;
    std::vector<Pair> pairs;

    // Input is an ASCII-folded key, alive for the duration of scoring.
    // Like Dice! keep Latin words, numbers, individual CJK characters and
    // adjacent pairs. Bound work per title, never truncate into a false match.
    explicit Terms(Word key) {
        if (key.size() > 256) return;
        for (size_t i = 0; i < key.size();) {
            const auto start = i;
            const auto c = static_cast<unsigned char>(key[i++]);
            if (c >= 0x80) {
                const size_t n = c < 0xc2 ? 0 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : c < 0xf5 ? 4 : 0;
                if (!n || start + n > key.size()) { words.clear(); return; }
                while (i < start + n) {
                    if ((key[i++] & 0xc0) != 0x80) { words.clear(); return; }
                }
                const auto ch = key.substr(start, n);
                if (ch == "　" || ch == "，" || ch == "。" || ch == "：" ||
                    ch == "（" || ch == "）" || ch == "·" || ch == "、") continue;
            } else if (c >= 'a' && c <= 'z') {
                while (i < key.size() && key[i] >= 'a' && key[i] <= 'z') ++i;
            } else if (c >= '0' && c <= '9') {
                while (i < key.size() && key[i] >= '0' && key[i] <= '9') ++i;
            } else continue;
            if (words.size() == 64) { words.clear(); return; }
            words.push_back(key.substr(start, i - start));
        }
        for (size_t i = 1; i < words.size(); ++i) pairs.emplace_back(words[i - 1], words[i]);
        std::sort(words.begin(), words.end());
        std::sort(pairs.begin(), pairs.end());
    }
};

template<class T>
inline int common(const std::vector<T>& a, const std::vector<T>& b) {
    int count = 0;
    auto i = a.begin(), j = b.begin();
    while (i != a.end() && j != b.end()) {
        if (*i < *j) ++i;
        else if (*j < *i) ++j;
        else { ++count; ++i; ++j; }
    }
    return count;
}

// A single misspelt English word can be suggested, never silently opened.
inline bool closeWord(Word a, Word b) {
    if (a.size() > b.size()) std::swap(a, b);
    if (a.size() < 4 || b.size() > a.size() + 1 || a.front() < 'a' || b.front() < 'a') return false;
    size_t i = 0;
    while (i < a.size() && a[i] == b[i]) ++i;
    if (i == a.size()) return true;
    if (a.size() != b.size()) return a.substr(i) == b.substr(i + 1);
    return a.substr(i + 1) == b.substr(i + 1) ||
        (i + 1 < a.size() && a[i] == b[i + 1] && a[i + 1] == b[i] && a.substr(i + 2) == b.substr(i + 2));
}

inline int similarity(const Terms& a, const Terms& b) {
    if (a.words.empty() || b.words.empty()) return 0;
    if (a.words.size() == 1 && b.words.size() == 1)
        return closeWord(a.words.front(), b.words.front()) ? 65 : 0;
    const int hits = common(a.words, b.words);
    if (hits < 2) return 0;
    const int total = static_cast<int>(a.words.size() + b.words.size());
    // Multiset Dice coefficients: word overlap has priority over word order.
    return 160 * hits / total + 40 * common(a.pairs, b.pairs) / (total - 2);
}

inline std::string fold(std::string text) {
    for (auto& c : text) if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return text;
}

// The caller supplies already scoped, deduplicated keys. No cached copies of
// plugin or private group topics can outlive a reload or a scope change.
inline std::vector<Match> suggest(const std::string& query, const std::vector<std::string>& keys) {
    if (query.size() > 256) return {};
    const auto folded = fold(query);
    const Terms needle(folded);
    if (needle.words.empty() || (needle.words.size() == 1 && needle.words.front().size() < 4)) return {};
    std::vector<Match> best;
    for (const auto& key : keys) {
        if (key.size() > 256 || key.find_first_of("\r\n") != std::string::npos) continue;
        const auto lower = fold(key);
        if (lower == "on" || lower == "off") continue; // .help on/off toggle the group setting
        const int score = similarity(needle, Terms(lower));
        if (score < 56) continue;
        auto it = std::lower_bound(best.begin(), best.end(), Match{key, score}, [](const auto& a, const auto& b) {
            return a.score != b.score ? a.score > b.score : a.key < b.key;
        });
        if (it == best.end() && best.size() == limit) continue;
        best.insert(it, {key, score});
        if (best.size() > limit) best.pop_back();
    }
    return best;
}
} // namespace dice::help_similarity
