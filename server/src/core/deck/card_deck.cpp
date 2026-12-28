#include "card_deck.h"
#include "../../common/logger.h"
#include "../../common/message_break.h"
#include "../../storage/legacy_import_resources.h"
#include "../../storage/legacy_dice2.h"
#include "../../storage/gb18030_decode.h"

#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <iterator>
#include <vector>
#include <limits>

namespace fs = std::filesystem;
using json = nlohmann::json;

namespace dice {

CardDeck::CardDeck() {
    std::random_device rd;
    rng_.seed(rd() ^ static_cast<uint64_t>(
        std::chrono::high_resolution_clock::now().time_since_epoch().count()));
    seedBuiltins();
}

// Minimal emergency fallbacks. Complete bundled decks are loaded from the
// release decks/ directory, followed by user overrides from data/decks/.
// Caller holds mutex_ (or single-thread construction). Reload re-seeds these.
void CardDeck::seedBuiltins() {
    decks_->put("数字",     {"0","1","2","3","4","5","6","7","8","9"});
    decks_->put("大写字母", {"A","B","C","D","E","F","G","H","I","J","K","L","M",
                             "N","O","P","Q","R","S","T","U","V","W","X","Y","Z"});
    decks_->put("小写字母", {"a","b","c","d","e","f","g","h","i","j","k","l","m",
                             "n","o","p","q","r","s","t","u","v","w","x","y","z"});
    decks_->put("天干",     {"甲","乙","丙","丁","戊","己","庚","辛","壬","癸"});
    decks_->put("地支",     {"子","丑","寅","卯","辰","巳","午","未","申","酉","戌","亥"});
    decks_->put("八卦",     {"乾","坤","震","巽","坎","离","艮","兑"});
    // .name / .nnn draw from these; the bundled file replaces them with full lists.
    decks_->put("first_name_cn", {"赵","钱","孙","李","周","吴","郑","王","冯","陈","杨","黄","张","刘","林","何"});
    decks_->put("last_name_cn",  {"伟","芳","娜","敏","静","丽","强","磊","军","洋","勇","艳","杰","涛","明","超","霞","怡"});
    decks_->put("first_name_en", {"James","Mary","John","Patricia","Robert","Jennifer","Michael",
                                  "Linda","William","Elizabeth","David","Susan","Richard","Karen"});
    decks_->put("last_name_en",  {"Smith","Johnson","Williams","Brown","Jones","Garcia","Miller",
                                  "Davis","Wilson","Moore","Taylor","Anderson","Thomas","Harris"});
    decks_->put("first_name_jp", {"佐藤","铃木","高橋","田中","渡边","伊藤","山本","中村","小林","加藤"});
    decks_->put("last_name_jp",  {"翔太","結衣","大輔","美咲","健一","葵","直樹","愛","拓海","涼"});
    decks_->put("随机姓名_cn", {"{first_name_cn}{last_name_cn}"});
    decks_->put("随机姓名_en", {"{first_name_en}·{last_name_en}"});
    decks_->put("随机姓名_jp", {"{first_name_jp}{last_name_jp}"});
    decks_->put("随机姓名",    {"{随机姓名_cn}","{随机姓名_en}","{随机姓名_jp}"});
}

void CardDeck::Catalog::put(const std::string& name, Deck cards) {
    decks[name] = std::move(cards);
    const auto [it, added] = folded.emplace(lower(name), name);
    if (!added && name < it->second) it->second = name;
}

std::optional<std::string> CardDeck::Catalog::key(const std::string& name) const {
    if (decks.count(name)) return name;
    const auto it = folded.find(lower(name));
    if (it == folded.end()) return std::nullopt;
    return it->second;
}

const CardDeck::Deck* CardDeck::Catalog::find(const std::string& name) const {
    const auto actual = key(name);
    return actual ? &decks.at(*actual) : nullptr;
}

std::string CardDeck::lower(const std::string& s) {
    std::string r = s;
    std::transform(r.begin(), r.end(), r.begin(),
        [](unsigned char c){ return static_cast<char>(std::tolower(c)); });
    return r;
}

const CardDeck::Deck* CardDeck::find(const std::string& name) const {
    return decks_->find(name);
}

bool CardDeck::has(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mutex_);
    return find(name) != nullptr;
}

std::optional<std::vector<std::string>> CardDeck::entries(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto* deck = find(name);
    return deck ? std::optional<std::vector<std::string>>(*deck) : std::nullopt;
}

size_t CardDeck::deckCount() const {
    std::lock_guard<std::mutex> lk(mutex_);
    return decks_->decks.size();
}

std::optional<std::string> CardDeck::key(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mutex_);
    return decks_->key(name);
}

std::vector<std::string> CardDeck::deckNames(bool listedOnly) const {
    std::lock_guard<std::mutex> lk(mutex_);
    std::vector<std::string> names;
    names.reserve(decks_->decks.size());
    for (const auto& [k, _] : decks_->decks)
        if (!listedOnly || (!k.starts_with("_") && !decks_->unlisted.count(k))) names.push_back(k);
    std::sort(names.begin(), names.end());
    return names;
}

static bool isBundledDeckDir(const std::string& dir) {
    const fs::path path = fs::path(std::u8string(dir.begin(), dir.end())).lexically_normal();
    auto text = [](const fs::path& part) {
        auto value = part.u8string();
        std::string result(value.begin(), value.end());
        std::transform(result.begin(), result.end(), result.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return result;
    };
    return text(path.filename()) == "decks" && text(path.parent_path().filename()) != "data";
}

int CardDeck::loadDir(const std::string& dir) {
    std::lock_guard<std::mutex> lk(mutex_);
    return loadDirLocked(dir, isBundledDeckDir(dir));
}

void CardDeck::reload(const std::vector<std::string>& dirs) {
    std::lock_guard<std::mutex> lk(mutex_);
    decks_ = std::make_shared<Catalog>();
    sourceFiles_.clear();
    for (auto& info : fileInfo_) info.clear();
    seedBuiltins();                       // 重新铺内置牌堆
    for (const auto& d : dirs) loadDirLocked(d, isBundledDeckDir(d));
}

int CardDeck::loadDirLocked(const std::string& dir, bool bundled) {   // caller holds mutex_
    if (decks_.use_count() != 1) decks_ = std::make_shared<Catalog>(*decks_);
    std::string d = dir;
    if (!fs::exists(d) && fs::exists("../" + dir)) d = "../" + dir;
    if (!fs::exists(d)) {
        DICE_LOG_DEBUG("牌堆目录「{}」不存在，本次跳过该目录。", dir);
        return 0;
    }
    // 文件名转 UTF-8：Windows 上 path::string() 返回系统 ANSI 码页(中文系统=GBK)，
    // 直接进 JSON/日志会变方块问号；u8string() 才是 UTF-8（测试机 Win2016 复现）。
    auto u8name = [](const fs::path& p) { return migration_resources::utf8(p.filename()); };
    const bool rulepack = dir.starts_with("data/rulepacks/");
    if (!rulepack) dice::legacy2::repairEncodedNames(d);
    auto repairPath = [&](fs::path path) {
        const auto name = u8name(path);
        if (migration_resources::validUtf8(name)) {
            const auto decoded = dice::legacy2::decodeLegacyName(name);
            if (!decoded.empty() && decoded != name) {
                const auto dest = path.parent_path() / migration_resources::fromUtf8(decoded);
                std::error_code renameEc;
                if (!fs::exists(dest, renameEc) && !renameEc) fs::rename(path, dest, renameEc);
                if (!renameEc && fs::exists(dest)) return dest;
            }
            return path;
        }
        try {
            const auto dest = path.parent_path() / migration_resources::fromUtf8(legacy2::gbkToUtf8(name));
            std::error_code ec;
            if (!fs::exists(dest, ec) && !ec) fs::rename(path, dest, ec);
            if (!ec && fs::exists(dest)) return dest;
        } catch (const std::exception& e) {
            DICE_LOG_WARN("牌堆文件「{}」文件名不是 UTF-8：{}", name, e.what());
        }
        return path;
    };
    auto parseDeckFile = [&](const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        std::string text{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        if (migration_resources::validUtf8(text)) return deck_files::parseDeck(u8name(path), text);
        text = legacy2::gbkToUtf8(text);
        auto document = deck_files::parseDeck(u8name(path), text);
        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (out) out.write(text.data(), static_cast<std::streamsize>(text.size()));
        return document;
    };
    std::vector<fs::directory_entry> entries;
    for (const auto& entry : fs::directory_iterator(d)) entries.push_back(entry);
    std::sort(entries.begin(), entries.end(), [&](const auto& lhs, const auto& rhs) {
        return lower(u8name(lhs.path().filename())) < lower(u8name(rhs.path().filename()));
    });
    int count = 0;
    for (const auto& entry : entries) {
        if (!entry.is_regular_file() || !deck_files::isDeckFilename(u8name(entry.path())) || u8name(entry.path()) == "info.yaml") continue;
        const auto path = repairPath(entry.path());
        try {
            const json j = parseDeckFile(path);
            const auto listed = deck_files::listedDecks(j);
            fileInfo_[bundled][u8name(path)] = deck_files::deckInfo(j);
            for (auto it = j.begin(); it != j.end(); ++it) {
                if (!it.value().is_array()) continue;
                Deck cards;
                for (const auto& c : it.value())
                    if (c.is_string()) cards.push_back(c.get<std::string>());
                if (!cards.empty()) {
                    decks_->put(it.key(), std::move(cards));
                    if (listed.empty() || std::find(listed.begin(), listed.end(), it.key()) != listed.end()) decks_->unlisted.erase(it.key());
                    else decks_->unlisted[it.key()] = true;
                    if (rulepack) sourceFiles_.erase(it.key());   // 随规则包管理，牌堆页只列出名称
                    else sourceFiles_[it.key()] = {u8name(path), bundled};
                    ++count;
                }
            }
            DICE_LOG_DEBUG("已读取牌堆文件「{}」。", u8name(path.filename()));
        } catch (const std::exception& e) {
            DICE_LOG_WARN("牌堆文件「{}」解析失败，已跳过：{}", u8name(path.filename()), e.what());
        }
    }
    return count;
}

std::string CardDeck::getSourceFile(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto key = decks_->key(name);
    const auto it = key ? sourceFiles_.find(*key) : sourceFiles_.end();
    return (it != sourceFiles_.end()) ? it->second.filename : "";
}

deck_files::DeckFileInfo CardDeck::fileInfo(const SourceInfo& source) const {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto& files = fileInfo_[source.bundled];
    const auto it = files.find(source.filename);
    return it == files.end() ? deck_files::DeckFileInfo{} : it->second;
}

std::optional<CardDeck::SourceInfo> CardDeck::getSourceInfo(const std::string& name) const {
    std::lock_guard<std::mutex> lk(mutex_);
    const auto key = decks_->key(name);
    const auto it = key ? sourceFiles_.find(*key) : sourceFiles_.end();
    if (it == sourceFiles_.end()) return std::nullopt;
    return it->second;
}

std::optional<std::string> CardDeck::drawFromDeck(const std::string& name) {
    ReferenceContext context; prepare(context);
    const auto* deck = context.catalog->find(name);
    if (!deck) return std::nullopt;
    const auto text = drawShared(*deck, context, 0);
    return safe_template::materialize(text, {}, context.budget);
}

std::optional<std::vector<std::string>> CardDeck::drawCards(const std::string& name, int count) {
    auto cards = entries(name);
    if (!cards) return std::nullopt;
    std::vector<std::string> drawn;
    while (count-- > 0 && !cards->empty()) {
        ReferenceContext context; prepare(context);
        drawn.push_back(safe_template::materialize(drawCard(*cards, false, context, 0), {}, context.budget));
    }
    return drawn;
}

std::string CardDeck::expandReference(const std::string& token, ReferenceContext& context) {
    prepare(context);
    return safe_template::materialize(expand("{" + token + "}", context, 0), {}, context.budget);
}

void CardDeck::prepare(ReferenceContext& context) const {
    if (context.catalog) return;
    { std::lock_guard<std::mutex> lock(mutex_); context.catalog = decks_; }
    context.budget.read = safe_template::contextRead;
    context.budget.length = safe_template::contextLength;
    context.budget.delay = safe_template::contextDelay;
}

std::string CardDeck::expandText(const std::string& text) {
    ReferenceContext context; prepare(context);
    return safe_template::materialize(expand(text, context, 0), {}, context.budget);
}

CardDeck::Weight CardDeck::cardWeight(const std::string& card, ReferenceContext& context, unsigned depth) {
    const size_t close = card.starts_with("::") ? card.find("::", 2) : std::string::npos;
    if (close == std::string::npos) return {};
    std::string number = card.substr(2, close - 2);
    if (number.find_first_of("[{") != std::string::npos) number = safe_template::materialize(expand(number, context, depth + 1), {}, context.budget);
    try { if (const long long n = std::stoll(number); n > 0) return {n, close + 2}; }
    catch (...) {}
    return {};
}

bool CardDeck::pickCard(const Deck& deck, size_t& idx, Weight& weight, ReferenceContext& context, unsigned depth) {
    std::vector<Weight> weights;
    std::vector<long long> cumulative;
    weights.reserve(deck.size());
    cumulative.reserve(deck.size());
    long long total = 0;
    for (const auto& card : deck) {
        weights.push_back(cardWeight(card, context, depth));
        const long long count = weights.back().count;
        if (count > (std::numeric_limits<long long>::max)() - total) return false;
        total += count;
        cumulative.push_back(total);
    }
    if (total <= 0) return false;
    std::uniform_int_distribution<long long> dist(0, total - 1);
    long long roll;
    { std::lock_guard<std::mutex> lock(mutex_); roll = dist(rng_); }
    idx = static_cast<size_t>(
        std::upper_bound(cumulative.begin(), cumulative.end(), roll) - cumulative.begin());
    if (idx >= deck.size()) idx = deck.size() - 1;
    weight = weights[idx];
    return true;
}

std::string CardDeck::drawShared(const Deck& deck, ReferenceContext& context, unsigned depth) {
    if (deck.empty() || depth >= 32 || !context.budget.nodes || !context.budget.bytes) return "";
    size_t idx = 0; Weight weight;
    if (!pickCard(deck, idx, weight, context, depth)) return "";
    return expand(deck[idx].substr(weight.text), context, depth + 1);
}

std::string CardDeck::drawCard(Deck& deck, bool back, ReferenceContext& context, unsigned depth) {
    if (back) return drawShared(deck, context, depth);
    if (deck.empty() || depth >= 32 || !context.budget.nodes || !context.budget.bytes) return "";
    size_t idx = 0; Weight weight;
    if (!pickCard(deck, idx, weight, context, depth)) return "";
    std::string chosen = deck[idx].substr(weight.text);
    if (weight.count <= 1) deck.erase(deck.begin() + idx);
    else deck[idx] = "::" + std::to_string(weight.count - 1) + "::" + chosen;
    return expand(chosen, context, depth + 1);
}

// 「像骰子/算式」：含数字，且只由 0-9 d/D + - * / ( ) 空格 组成（k/h/l/x 等也放行）。
static bool looksDice(const std::string& s) {
    if (s.empty()) return false;
    bool hasDigit = false;
    for (unsigned char c : s) {
        if (std::isdigit(c)) { hasDigit = true; continue; }
        if (c=='d'||c=='D'||c=='+'||c=='-'||c=='*'||c=='/'||c=='('||c==')'||c==' '||
            c=='k'||c=='K'||c=='h'||c=='H'||c=='l'||c=='L'||c=='x'||c=='X') continue;
        return false;
    }
    return hasDigit;
}

// Image / CQ codes must not be treated as dice. [CQ:image,file=…] has a colon so
// the old scan caught it; the platform-neutral [img,file=…] does not, and
// engine.roll() of that string fails → 0. Deck cards like
// "[img,file=data/images/TAROT/a17.jpg]大吉" were therefore sent as "0大吉".
static bool looksMediaCode(const std::string& inner) {
    auto starts = [&](const char* prefix) { return inner.rfind(prefix, 0) == 0; };
    if (starts("CQ:") || starts("img,") || starts("img:") || starts("image:")
        || starts("图:") || starts("图片:") || inner.find("file=") != std::string::npos)
        return true;
    size_t braces = 0;
    for (size_t i = 0; i < inner.size(); ++i) {
        if (sample_template::escaped(inner, i)) continue;
        if (inner[i] == '{') ++braces;
        else if (inner[i] == '}' && braces) --braces;
        else if (!braces && (inner[i] == ':' || static_cast<unsigned char>(inner[i]) >= 128))
            return true;
    }
    return false;
}

// Convert only authored square-bracket dice blocks into an internal reference.
// This happens BEFORE interpolation; a nickname containing [1d100] is just data.
static std::string deckDiceSyntax(const std::string& text) {
    std::string out;
    for (size_t pos = 0; pos < text.size();) {
        if (text[pos] != '[' || sample_template::escaped(text, pos)) {
            out += text[pos++]; continue;
        }
        const auto end = text.find(']', pos + 1);
        if (end == std::string::npos) { out += text.substr(pos); break; }
        const auto inner = text.substr(pos + 1, end - pos - 1);
        out += looksMediaCode(inner) ? text.substr(pos, end - pos + 1)
            : "{" + std::string("\x1e") + "deck-roll:" + inner + "}";
        pos = end + 1;
    }
    return out;
}

std::string CardDeck::expand(const std::string& expr, ReferenceContext& context, unsigned depth) {
    auto& budget = context.budget;
    if (depth >= 32 || expr.size() > 4 * 1024 * 1024 || !budget.nodes || !budget.bytes) return "";
    auto program = safe_template::compile(deckDiceSyntax(expr));
    const auto deckName = [](std::string name) {
        if (!name.empty() && name.front() == '%') name.erase(0, 1);
        return name;
    };
    const auto references = [&](auto&& self, std::vector<safe_template::Node>& nodes) -> void {
        for (auto& node : nodes) {
            if (node.kind != safe_template::Kind::literal && node.text.size() >= 2) {
                const auto authored = node.text.substr(1, node.text.size() - 2);
                // Keep existing decks named like variables/control macros usable.
                if (context.catalog->key(deckName(authored))) {
                    node.kind = safe_template::Kind::reference; node.field = authored; node.branches.clear();
                } else if (node.kind == safe_template::Kind::reference) node.field = "text:" + node.field;
            }
            for (auto& branch : node.branches) self(self, branch);
        }
    };
    references(references, program.nodes);
    const safe_template::Resolve resolve = [&](const std::string& token, unsigned nested, safe_template::Budget& remaining) -> std::optional<std::string> {
        if (token.rfind(std::string("\x1e") + "deck-roll:", 0) == 0) {
            if (!diceEval_) return "[" + token.substr(11) + "]";
            const auto expression = safe_template::materialize(expand(token.substr(11), context, nested), {}, remaining);
            if (!remaining.nodes || !remaining.bytes) return "";
            if (!looksDice(expression)) return safe_template::hold("[" + expression + "]", remaining);
            return safe_template::hold(std::to_string(diceEval_(expression)), remaining);
        }
        const bool back = !token.empty() && token.front() == '%';
        const auto name = back ? token.substr(1) : token;
        if (const auto key = context.catalog->key(name)) {
            const auto& deck = context.catalog->decks.at(*key);
            if (back) return drawShared(deck, context, nested);
            auto& cards = context.decks[*key];
            if (cards.empty()) cards = deck;
            return drawCard(cards, false, context, nested);
        }
        if (helpLookup_) if (const auto help = helpLookup_(name)) return expand(*help, context, nested);
        auto dice = name;
        while (!dice.empty() && (dice.front() == '%' || dice.front() == '_')) dice.erase(0, 1);
        if (diceEval_ && looksDice(dice)) return safe_template::hold(std::to_string(diceEval_(dice)), remaining);
        return std::nullopt;
    };
    const safe_template::Literal literal = [](std::string_view text) {
        std::string out;
        for (size_t i = 0; i < text.size(); ++i) {
            if (text[i] == '\\' && i + 1 < text.size() && (text[i + 1] == '[' || text[i + 1] == '{')) ++i;
            out += text[i];
        }
        return out;
    };
    return safe_template::expand(program.nodes, {}, resolve, depth, budget, literal, resolve);
}

}  // namespace dice
