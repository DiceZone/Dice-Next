#include "i18n.h"
#include "../common/weighted_templates.h"
#include "../common/logger.h"
#include "../common/markdown.h"
#include "../common/sample_template.h"
#include "../common/presentation_style.h"
#include "../storage/legacy_message_keys.h"
#include <algorithm>

#include <fstream>
#include <filesystem>
#include <sstream>
#include <cctype>

namespace fs = std::filesystem;

namespace dice {

static void flattenNode(const json& node, const std::string& prefix,
                        std::map<std::string, std::string>& out);

thread_local bool I18n::outboundCaptureActive_ = false;
thread_local bool I18n::outboundCaptureMarkdown_ = false;
thread_local ContentFormat I18n::outboundPreferredOutput_ = ContentFormat::kMarkdown;
thread_local PresentationStyle I18n::outboundPresentationStyle_ = PresentationStyle::kStandard;
thread_local std::optional<int> I18n::scopedPersonaId_ = std::nullopt;
thread_local const std::map<std::string, I18n::TemplateValue>* I18n::scopedTexts_ = nullptr;

I18n::TextScope::TextScope(const std::map<std::string, std::string>& texts) : previous_(scopedTexts_) {
    for (const auto& [key, value] : texts) texts_.emplace(key, prepareTemplate(value, ContentFormat::kPlainText));
    scopedTexts_ = &texts_;
}

I18n::PersonaScope::PersonaScope(int personaId)
    : previous_(I18n::scopedPersonaId_) {
    I18n::scopedPersonaId_ = personaId;
}

I18n::PersonaScope::~PersonaScope() {
    I18n::scopedPersonaId_ = previous_;
}

// ═══════════════════════════════════════════════════════════════
// Construction
// ═══════════════════════════════════════════════════════════════

I18n::I18n(std::string resourceDir, Locale defaultLocale)
    : resourceDir_(std::move(resourceDir))
    , defaultLocale_(defaultLocale) {}

std::vector<Locale> I18n::supportedLocales() {
    return {Locale::kZhHant, Locale::kZhHans, Locale::kEn, Locale::kJa};
}

// ═══════════════════════════════════════════════════════════════
// Loading
// ═══════════════════════════════════════════════════════════════

bool I18n::load() {
    std::lock_guard<std::mutex> lock(mutex_);

    // Resolve the resource directory: prefer the configured path, but
    // fall back to a parent-relative copy (handy when the binary runs
    // from a build/ subfolder) — mirrors the web/dist lookup in main.cpp.
    std::string dir = resourceDir_;
    if (!fs::exists(dir) && fs::exists("../" + resourceDir_)) {
        dir = "../" + resourceDir_;
    }

    bundles_.clear();
    preparedBundles_.clear();
    preparedStyleBundles_.clear();
    keywordMap_.clear();
    int loaded = 0;

    for (Locale loc : supportedLocales()) {
        fs::path file = fs::path(dir) / (std::string(localeToString(loc)) + ".json");
        if (!fs::exists(file)) {
            DICE_LOG_WARN("翻译资源文件不存在：{}", file.string());
            continue;
        }
        try {
            std::ifstream in(file);
            json j;
            in >> j;
            bundles_[loc] = std::move(j);
            ++loaded;
            DICE_LOG_DEBUG("语言「{}」已从「{}」读取。",
                          localeToString(loc), file.string());
        } catch (const std::exception& e) {
            DICE_LOG_ERROR("翻译资源「{}」解析失败：{}", file.string(), e.what());
        }
    }

    // ── 自定义翻译文件 —— 加载目录里内置四语之外的所有 <code>.json。
    // 文件名(去扩展名)即语言码，注册为动态 Locale；用户可自加任意语言。
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec) || e.path().extension() != ".json") continue;
        std::string code = e.path().stem().string();
        if (code == "zh-Hans" || code == "zh-Hant" || code == "en" || code == "ja") continue;
        if (code.empty() || code[0] == '_') continue;   // _开头保留（模板/示例）
        try {
            std::ifstream in(e.path());
            json j;
            in >> j;
            if (!j.is_object()) continue;
            Locale loc = registerCustomLocale(code);
            bundles_[loc] = std::move(j);
            ++loaded;
            DICE_LOG_INFO("自定义语言「{}」已从「{}」读取。", code, e.path().string());
        } catch (const std::exception& ex) {
            DICE_LOG_ERROR("自定义翻译「{}」解析失败：{}", e.path().string(), ex.what());
        }
    }

    // ── 汇总 .lang 切换关键词 —— 每个包（含内置）可在 `_meta.keywords`
    // 声明触发词（如 ["ko","korean","韩语","한국어"]）；语言码本身恒可用。
    auto lower = [](std::string s) {
        for (auto& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    };
    for (const auto& [loc, j] : bundles_) {
        keywordMap_[lower(localeToString(loc))] = loc;
        if (j.contains("_meta") && j["_meta"].is_object() &&
            j["_meta"].contains("keywords") && j["_meta"]["keywords"].is_array()) {
            for (const auto& kw : j["_meta"]["keywords"])
                if (kw.is_string() && !kw.get<std::string>().empty())
                    keywordMap_[lower(kw.get<std::string>())] = loc;
        }
    }

    // Build both runtime forms once at load/reload time. The Markdown source
    // remains canonical; plainValue is derived and never edited independently.
    for (const auto& [loc, bundle] : bundles_) {
        std::map<std::string, std::string> flat;
        flattenNode(bundle, "", flat);
        auto& prepared = preparedBundles_[loc];
        for (const auto& [key, value] : flat) {
            const ContentFormat format = trustedTemplateFormat(value);
            prepared.emplace(key, prepareTemplate(value, format));
        }
    }

    // Optional partial overlays contain the historical wording or enhanced
    // visual templates only. Missing keys deliberately fall back to the
    // standard bundle, so the three profiles never become three drifting full
    // copies of every locale.
    for (const auto& [style, folder] : std::vector<std::pair<PresentationStyle, std::string>>{
             {PresentationStyle::kTraditional, "traditional"},
             {PresentationStyle::kVisual, "visual"}}) {
        for (const auto& [loc, ignored] : bundles_) {
            (void)ignored;
            const fs::path file = fs::path(dir) / "styles" / folder /
                (std::string(localeToString(loc)) + ".json");
            if (!fs::exists(file)) continue;
            try {
                std::ifstream in(file);
                json overlay; in >> overlay;
                std::map<std::string, std::string> flat;
                flattenNode(overlay, "", flat);
                auto& prepared = preparedStyleBundles_[style][loc];
                for (const auto& [key, value] : flat)
                    prepared.emplace(key, prepareTemplate(value, trustedTemplateFormat(value)));
            } catch (const std::exception& e) {
                DICE_LOG_ERROR("回复显示预设「{}」解析失败：{}", file.string(), e.what());
            }
        }
    }

    if (loaded == 0) {
        DICE_LOG_ERROR("I18n: no locale bundles loaded from '{}' — "
                       "replies will fall back to raw keys", dir);
        return false;
    }
    return true;
}

// ═══════════════════════════════════════════════════════════════
// custom-locale helpers
// ═══════════════════════════════════════════════════════════════

std::optional<Locale> I18n::localeForKeyword(const std::string& input) const {
    std::string s;
    for (char c : input) s += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    // trim
    auto b = s.find_first_not_of(" \t\r\n");
    if (b == std::string::npos) return std::nullopt;
    auto e = s.find_last_not_of(" \t\r\n");
    s = s.substr(b, e - b + 1);
    std::lock_guard<std::mutex> lock(mutex_);
    if (auto it = keywordMap_.find(s); it != keywordMap_.end()) return it->second;
    return std::nullopt;
}

std::string I18n::localeDisplayName(Locale loc) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = bundles_.find(loc);
    if (it != bundles_.end()) {
        const json& j = it->second;
        if (j.contains("_meta") && j["_meta"].is_object() && j["_meta"].contains("name") &&
            j["_meta"]["name"].is_string())
            return j["_meta"]["name"].get<std::string>();
        if (j.contains("lang") && j["lang"].is_object() && j["lang"].contains("name") &&
            j["lang"]["name"].is_string())
            return j["lang"]["name"].get<std::string>();
    }
    return localeToString(loc);
}

std::vector<std::pair<std::string, std::string>> I18n::listLocales() const {
    std::vector<std::pair<std::string, std::string>> out;
    std::vector<Locale> locs;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& [loc, _] : bundles_) locs.push_back(loc);
    }
    for (Locale loc : locs)
        out.emplace_back(localeToString(loc), localeDisplayName(loc));
    return out;
}

bool I18n::reload() {
    DICE_LOG_INFO("正在重新读取回复翻译资源。");
    return load();
}

// Recursively flatten a json object into dotted keys for every string leaf.
static void flattenNode(const json& node, const std::string& prefix,
                        std::map<std::string, std::string>& out) {
    if (node.is_object()) {
        for (auto it = node.begin(); it != node.end(); ++it)
            flattenNode(it.value(), prefix.empty() ? it.key() : prefix + "." + it.key(), out);
    } else if (node.is_string()) {
        out[prefix] = node.get<std::string>();
    }
}

static size_t backtickRunLength(const std::string& text, size_t pos) {
    size_t length = 0;
    while (pos + length < text.size() && text[pos + length] == '`') ++length;
    return length;
}

static size_t findMatchingBacktickRun(const std::string& text, size_t pos,
                                      size_t wantedLength) {
    while (pos < text.size()) {
        const size_t found = text.find('`', pos);
        if (found == std::string::npos) return found;
        const size_t length = backtickRunLength(text, found);
        if (length == wantedLength) return found;
        pos = found + length;
    }
    return std::string::npos;
}

static size_t longestBacktickRun(const std::string& text) {
    size_t longest = 0;
    for (size_t pos = 0; pos < text.size();) {
        const size_t found = text.find('`', pos);
        if (found == std::string::npos) break;
        const size_t length = backtickRunLength(text, found);
        longest = std::max(longest, length);
        pos = found + length;
    }
    return longest;
}

std::map<std::string, std::string> I18n::flatten(Locale loc) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<std::string, std::string> out;
    auto it = bundles_.find(loc);
    if (it != bundles_.end()) flattenNode(it->second, "", out);
    // `_meta`（显示名/切换关键词）不是文案，别混进「全部文本」编辑器。
    for (auto e = out.begin(); e != out.end();)
        e = (e->first.rfind("_meta", 0) == 0) ? out.erase(e) : std::next(e);
    return out;
}

std::vector<I18n::HelpTemplate> I18n::helpTemplates(Locale loc, bool withPersona) const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::map<std::string, HelpTemplate> entries;
    auto merge = [&](const auto& source, Locale language, bool builtin, bool customized) {
        const auto bundle = source.find(language);
        if (bundle == source.end()) return;
        for (const auto& [key, value] : bundle->second) {
            if (key.rfind("help.topic.", 0) != 0 || key.size() <= 11) continue;
            const bool hadDefault = entries.count(key) && entries.at(key).builtin;
            entries[key] = {key, value.value, value.format, language, builtin || hadDefault, customized};
        }
    };
    const int persona = scopedPersonaId_.value_or(activePersonaId_);
    auto mergeLocale = [&](Locale language) {
        merge(preparedBundles_, language, true, false);
        merge(overrides_, language, false, true);
        if (withPersona) {
            const auto found = preparedPersonaBundles_.find(persona);
            if (found != preparedPersonaBundles_.end()) merge(found->second, language, false, true);
        }
    };
    if (loc != defaultLocale_) mergeLocale(defaultLocale_);
    mergeLocale(loc);
    std::vector<HelpTemplate> result;
    result.reserve(entries.size());
    for (auto& [key, entry] : entries) result.push_back(std::move(entry));
    // Preserve builtin precedence even for override-only case variants such
    // as help.topic.R. Both the runtime and management use ASCII-folded topics.
    std::stable_partition(result.begin(), result.end(), [](const HelpTemplate& entry) { return entry.builtin; });
    return result;
}

// ═══════════════════════════════════════════════════════════════
// Lookup
// ═══════════════════════════════════════════════════════════════

const json* I18n::lookupNode(Locale loc, const std::string& key) const {
    auto it = bundles_.find(loc);
    if (it == bundles_.end()) return nullptr;

    const json* node = &it->second;
    std::stringstream ss(key);
    std::string segment;
    while (std::getline(ss, segment, '.')) {
        if (!node->is_object() || !node->contains(segment)) {
            return nullptr;
        }
        node = &(*node)[segment];
    }
    return (node->is_string()) ? node : nullptr;
}

const I18n::TemplateValue* I18n::findTemplate(Locale loc, const std::string& key, bool skipEmpty) const {
    auto findIn = [&](const auto& source, Locale wanted) -> const TemplateValue* {
        auto localeIt = source.find(wanted);
        if (localeIt == source.end()) return nullptr;
        auto keyIt = localeIt->second.find(key);
        if (keyIt == localeIt->second.end() || (skipEmpty && keyIt->second.value.empty())) return nullptr;
        return &keyIt->second;
    };

    const int personaId = scopedPersonaId_.value_or(activePersonaId_);
    auto personaIt = preparedPersonaBundles_.find(personaId);

    // A selected persona customises the effective reply set.  The editable
    // global override remains its base/fallback, rather than masking the
    // persona entry with the same key.
    if (personaIt != preparedPersonaBundles_.end())
        if (auto value = findIn(personaIt->second, loc)) return value;
    if (scopedTexts_)
        if (const auto it = scopedTexts_->find(key); it != scopedTexts_->end() && !(skipEmpty && it->second.value.empty())) return &it->second;
    if (auto value = findIn(overrides_, loc)) return value;
    // Reason variants are optional customisations of the same roll. A user who
    // only customised the ordinary reply must not fall back to a built-in style
    // just because the parser classified some input as a reason. Explicit
    // reason overrides (including intentionally empty ones) still win.
    const char* reasonBase = key == "dice.roll.result_reason" ? "dice.roll.result"
        : key == "dice.roll.multi_reason" ? "dice.roll.multi" : nullptr;
    if (reasonBase)
        if (auto value = configuredTemplate(loc, reasonBase)) return value;
    if (outboundCaptureActive_ && outboundPresentationStyle_ != PresentationStyle::kStandard) {
        auto styleIt = preparedStyleBundles_.find(outboundPresentationStyle_);
        if (styleIt != preparedStyleBundles_.end())
            if (auto value = findIn(styleIt->second, loc)) return value;
    }
    if (auto value = findIn(preparedBundles_, loc)) return value;

    // A declared empty outcome slot inherits in this language rather than
    // unexpectedly borrowing an outcome override from the fallback language.
    if (skipEmpty) {
        const auto bundle = preparedBundles_.find(loc);
        if (bundle != preparedBundles_.end() && bundle->second.count(key)) return nullptr;
    }

    // default locale uses the same layer order.
    if (loc != defaultLocale_) {
        if (personaIt != preparedPersonaBundles_.end())
            if (auto value = findIn(personaIt->second, defaultLocale_)) return value;
        if (auto value = findIn(overrides_, defaultLocale_)) return value;
        if (reasonBase)
            if (auto value = configuredTemplate(defaultLocale_, reasonBase)) return value;
        if (outboundCaptureActive_ && outboundPresentationStyle_ != PresentationStyle::kStandard) {
            auto styleIt = preparedStyleBundles_.find(outboundPresentationStyle_);
            if (styleIt != preparedStyleBundles_.end())
                if (auto value = findIn(styleIt->second, defaultLocale_)) return value;
        }
        if (auto value = findIn(preparedBundles_, defaultLocale_)) return value;
    }
    return nullptr;
}

std::string I18n::tr(Locale loc, const std::string& key, const Args& args) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto* value = findTemplate(loc, key)) return renderTemplate(*value, args, this, loc);

    DICE_LOG_DEBUG("回复词条「{}」在语言「{}」中未找到。",
                   key, localeToString(loc));
    return key;
}

std::optional<std::string> I18n::trCandidates(Locale loc, const std::vector<std::string>& keys,
                                           const Args& args, size_t* matched) const {
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t i = 0; i < keys.size(); ++i)
        if (const auto* value = findTemplate(loc, keys[i], true)) {
            if (matched) *matched = i;
            return renderTemplate(*value, args, this, loc);
        }
    return std::nullopt;
}

const I18n::TemplateValue* I18n::configuredTemplate(Locale loc, const std::string& key) const {
    const int persona = scopedPersonaId_.value_or(activePersonaId_);
    const auto selected = preparedPersonaBundles_.find(persona);
    if (selected != preparedPersonaBundles_.end()) {
        const auto locale = selected->second.find(loc);
        if (locale != selected->second.end()) {
            const auto entry = locale->second.find(key);
            if (entry != locale->second.end()) return &entry->second;
        }
    }
    if (scopedTexts_)
        if (const auto it = scopedTexts_->find(key); it != scopedTexts_->end()) return &it->second;
    const auto locale = overrides_.find(loc);
    if (locale == overrides_.end()) return nullptr;
    const auto entry = locale->second.find(key);
    return entry == locale->second.end() ? nullptr : &entry->second;
}

bool I18n::hasConfigured(Locale loc, const std::string& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return configuredTemplate(loc, key) != nullptr;
}

std::optional<std::string> I18n::trConfigured(Locale loc, const std::string& key, const Args& args) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto* value = configuredTemplate(loc, key)) return renderTemplate(*value, args, this, loc);
    return std::nullopt;
}

ReplyContent I18n::trFragment(Locale loc, const std::string& key, const Args& args) const {
    return captureFragment([&] { return tr(loc, key, args); });
}

std::optional<ReplyContent> I18n::trConfiguredFragment(Locale loc, const std::string& key,
                                                       const Args& args) const {
    std::optional<std::string> rendered;
    auto fragment = captureFragment([&] {
        rendered = trConfigured(loc, key, args);
        return rendered.value_or(std::string());
    });
    if (!rendered) return std::nullopt;
    return fragment;
}

namespace {
// '\x1e' never appears in an authored placeholder name, so a template cannot
// read or forge these entries.
constexpr char kFragmentMarker = '\x1e';
}

void I18n::putFragment(Args& args, const std::string& name, const ReplyContent& fragment) {
    args[name] = fragment.text;
    args[std::string(1, kFragmentMarker) + name] =
        (fragment.format == ContentFormat::kMarkdown ? "m" : "p") + fragment.text;
}

bool I18n::isFragmentMarker(const std::string& name) {
    return !name.empty() && name.front() == kFragmentMarker;
}

std::string I18n::fragmentPlainText(const Args& args, const std::string& name) {
    const auto value = args.find(name);
    if (value == args.end()) return {};
    const auto mark = args.find(std::string(1, kFragmentMarker) + name);
    const bool markdownFragment = mark != args.end() && !mark->second.empty() && mark->second.front() == 'm'
        && std::string_view(mark->second).substr(1) == value->second;
    return markdownFragment ? markdown::toPlainText(value->second) : value->second;
}

ContentFormat I18n::trustedTemplateFormat(const std::string& value) {
    return markdown::hasFormatting(value) ? ContentFormat::kMarkdown : ContentFormat::kPlainText;
}

I18n::TemplateValue I18n::prepareTemplate(const std::string& value,
                                           ContentFormat format) {
    TemplateValue prepared;
    prepared.value = value;
    const auto variants = weighted_templates::decode(value);
    for (const auto& variant : variants) {
        auto candidate = prepareTemplate(variant["text"].get<std::string>(), format);
        candidate.weight = variant["weight"].get<size_t>();
        prepared.choices.push_back(std::move(candidate));
    }
    if (!prepared.choices.empty()) { prepared.format = format; return prepared; }
    const auto authored = presentation::protectMathTemplates(value);
    prepared.plainValue = format == ContentFormat::kMarkdown
        ? markdown::toPlainText(authored) : authored;
    prepared.format = format;
    prepared.program = safe_template::compile(legacyv2::normalizeLegacyReferences(authored));
    prepared.plainProgram = safe_template::compile(legacyv2::normalizeLegacyReferences(prepared.plainValue));
    return prepared;
}

void I18n::beginOutboundCapture(ContentFormat preferredOutput, PresentationStyle style) {
    outboundCaptureActive_ = true;
    outboundCaptureMarkdown_ = false;
    outboundPreferredOutput_ = preferredOutput;
    outboundPresentationStyle_ = style;
}

PresentationStyle I18n::outboundPresentationStyle() {
    return outboundCaptureActive_ ? outboundPresentationStyle_ : PresentationStyle::kStandard;
}

ContentFormat I18n::endOutboundCapture() {
    const bool useMarkdown = outboundCaptureActive_ && outboundCaptureMarkdown_;
    outboundCaptureActive_ = false;
    outboundCaptureMarkdown_ = false;
    outboundPreferredOutput_ = ContentFormat::kMarkdown;
    outboundPresentationStyle_ = PresentationStyle::kStandard;
    return useMarkdown ? ContentFormat::kMarkdown : ContentFormat::kPlainText;
}

void I18n::noteOutboundFormat(ContentFormat format) {
    if (outboundCaptureActive_ && format == ContentFormat::kMarkdown)
        outboundCaptureMarkdown_ = true;
}

ReplyContent I18n::captureFragment(const std::function<std::string()>& render) {
    const bool active = outboundCaptureActive_, markdown = outboundCaptureMarkdown_;
    outboundCaptureActive_ = true;
    outboundCaptureMarkdown_ = false;
    auto restore = [&] {
        outboundCaptureMarkdown_ = markdown || (active && outboundCaptureMarkdown_);
        outboundCaptureActive_ = active;
    };
    try {
        ReplyContent result;
        result.text = render();
        result.format = outboundCaptureMarkdown_ ? ContentFormat::kMarkdown : ContentFormat::kPlainText;
        restore();
        return result;
    } catch (...) { restore(); throw; }
}

std::string I18n::previewTemplate(const std::string& value, const Args& args, ContentFormat format) {
    return renderTemplate(prepareTemplate(value, format), args);
}

std::string I18n::previewWithReferences(Locale loc, const std::string& value, const Args& args, ContentFormat format) const {
    const auto prepared = prepareTemplate(value, format);
    std::lock_guard<std::mutex> lock(mutex_);
    return renderTemplate(prepared, args, this, loc);
}

const I18n::TemplateValue& I18n::chooseTemplate(const TemplateValue& value) {
    if (!value.choices.empty()) {
        size_t total = 0;
        for (const auto& choice : value.choices) total += choice.weight;
        size_t ticket = sample_template::choose(total);
        for (const auto& choice : value.choices) {
            if (ticket < choice.weight) return chooseTemplate(choice);
            ticket -= choice.weight;
        }
    }
    return value;
}

std::string I18n::expandTemplate(const TemplateValue& value, const Args& args, ContentFormat output,
                               const I18n* owner, Locale loc, unsigned depth, safe_template::Budget& budget) {
    if (depth >= 32) return {};
    const auto& selected = chooseTemplate(value);
    const auto& program = output == ContentFormat::kPlainText ? selected.plainProgram : selected.program;
    const safe_template::Resolve resolve = [&](const std::string& key, unsigned nested, safe_template::Budget& remaining) -> std::optional<std::string> {
        if (!owner) return std::nullopt;
        if (const auto* referenced = owner->findTemplate(loc, key))
            return expandTemplate(*referenced, args, output, owner, loc, nested, remaining);
        return std::nullopt;
    };
    safe_template::Literal literal;
    if (output == ContentFormat::kMarkdown && selected.format == ContentFormat::kPlainText)
        literal = [](std::string_view text) { return markdown::escapeLiteral(std::string(text)); };

    // Fragments (see putFragment) are read through the named resolver so they
    // can be converted for this output and kept out of argument escaping.
    std::map<std::string, ContentFormat> fragments;
    for (const auto& [name, mark] : args) {
        if (!isFragmentMarker(name) || mark.empty()) continue;
        const auto value = args.find(name.substr(1));
        if (value != args.end() && std::string_view(mark).substr(1) == value->second)
            fragments[value->first] = mark.front() == 'm' ? ContentFormat::kMarkdown : ContentFormat::kPlainText;
    }
    if (fragments.empty()) return safe_template::expand(program.nodes, args, resolve, depth, budget, literal);
    Args visible;
    for (const auto& [name, value] : args)
        if (!isFragmentMarker(name) && !fragments.contains(name)) visible.emplace(name, value);
    const safe_template::Resolve named = [&](const std::string& field, unsigned, safe_template::Budget& remaining)
            -> std::optional<std::string> {
        const auto found = fragments.find(field);
        if (found == fragments.end()) return std::nullopt;
        const auto& text = args.at(field);
        const bool markdownFragment = found->second == ContentFormat::kMarkdown;
        if (output == ContentFormat::kMarkdown)
            return safe_template::holdAuthored(markdownFragment ? text : markdown::escapeLiteral(text), remaining);
        return safe_template::holdAuthored(markdownFragment ? markdown::toPlainText(text) : text, remaining);
    };
    return safe_template::expand(program.nodes, visible, resolve, depth, budget, literal, named);
}

std::string I18n::renderTemplate(const TemplateValue& source, const Args& args, const I18n* owner, Locale loc) {
    const auto& value = chooseTemplate(source);
    const bool usePreparedPlain = value.format == ContentFormat::kMarkdown &&
        outboundCaptureActive_ && outboundPreferredOutput_ == ContentFormat::kPlainText;
    const ContentFormat outputFormat = usePreparedPlain
        ? ContentFormat::kPlainText : value.format;
    safe_template::Budget budget;
    budget.read = safe_template::contextRead;
    budget.length = safe_template::contextLength;
    budget.delay = safe_template::contextDelay;
    std::string tmpl = expandTemplate(value, args, outputFormat, owner, loc, 0, budget);
    // Every evaluated variable is already an opaque slot. Keeping original
    // argument names here would interpolate escaped literals a second time.
    Args values;
    for (const auto& [key, computed] : budget.values) values[key] = computed;
    // TeX is not Markdown. A customized **success** label must enter the
    // formula as "success", while an ordinary player-supplied value stays literal.
    std::optional<Args> mathArgs;
    for (size_t pos = 0; (pos = tmpl.find("[[math-template:", pos)) != std::string::npos;) {
        const auto close = tmpl.find("]]", pos + 16), split = tmpl.find('|', pos + 16);
        if (close == std::string::npos) break;
        if (split == std::string::npos || split > close) { pos = close + 2; continue; }
        const auto formula = presentation::decodeActionField(std::string_view(tmpl).substr(pos + 16, split - pos - 16));
        if (!formula) { pos = close + 2; continue; }
        const auto fallback = interpolate(tmpl.substr(split + 1, close - split - 1), values);
        if (!mathArgs) {
            mathArgs = args;
            for (const auto& [name, _] : args) if (isFragmentMarker(name))
                (*mathArgs)[name.substr(1)] = fragmentPlainText(args, name.substr(1));
        }
        const auto component = "[[math-data:" + presentation::encodeActionField(presentation::expandMathVariables(*formula, *mathArgs))
            + "|" + presentation::encodeActionField(fallback) + "]]";
        tmpl.replace(pos, close + 2 - pos, component);
        pos += component.size();
    }
    // Action payloads are commands, not Markdown prose. Materialize only the
    // authored component's fields once and encode them before escaping text.
    // This also keeps ']]', '|', backslashes and template-looking user data
    // literal rather than letting them create another button.
    for (size_t pos = 0; (pos = tmpl.find("[[action:", pos)) != std::string::npos;) {
        const auto close = tmpl.find("]]", pos + 9);
        if (close == std::string::npos) break;
        const auto split = tmpl.find('|', pos + 9);
        if (split == std::string::npos || split > close) { pos = close + 2; continue; }
        const auto label = interpolate(tmpl.substr(pos + 9, split - pos - 9), values);
        const auto command = interpolate(tmpl.substr(split + 1, close - split - 1), values);
        const auto component = "[[action-data:" + presentation::encodeActionField(label) + "|"
            + presentation::encodeActionField(command) + "]]";
        tmpl.replace(pos, close + 2 - pos, component);
        pos += component.size();
    }
    noteOutboundFormat(outputFormat);
    if (outputFormat != ContentFormat::kMarkdown || values.empty())
        return interpolate(tmpl, values);

    // Markdown arguments normally need escaping, but doing so inside a code
    // span changes the visible text. Code-span placeholders stay literal.
    Args escaped;
    for (const auto& [name, arg] : values)
        escaped[name] = budget.authored.contains(name) ? arg : markdown::escapeLiteral(arg);

    std::string out;
    out.reserve(tmpl.size() + 32);
    size_t pos = 0;
    while (pos < tmpl.size()) {
        const size_t open = tmpl.find('`', pos);
        if (open == std::string::npos) {
            out += interpolate(tmpl.substr(pos), escaped);
            break;
        }
        out += interpolate(tmpl.substr(pos, open - pos), escaped);
        const size_t openingLength = backtickRunLength(tmpl, open);
        const size_t close = findMatchingBacktickRun(tmpl, open + openingLength,
                                                     openingLength);
        if (close == std::string::npos) {
            out += interpolate(tmpl.substr(open), escaped);
            break;
        }

        std::string body = interpolate(
            tmpl.substr(open + openingLength, close - open - openingLength), values);
        const size_t delimiterLength = std::max(openingLength,
                                                longestBacktickRun(body) + 1);
        const std::string delimiter(delimiterLength, '`');
        const bool onlySpaces = !body.empty() && body.find_first_not_of(' ') == std::string::npos;
        const bool pad = !body.empty() && !onlySpaces &&
            (body.front() == '`' || body.back() == '`' ||
             (body.front() == ' ' && body.back() == ' '));
        out += delimiter;
        if (pad) out += ' ';
        out += body;
        if (pad) out += ' ';
        out += delimiter;
        pos = close + openingLength;
    }
    return out;
}

// ═══════════════════════════════════════════════════════════════
// Interpolation
// ═══════════════════════════════════════════════════════════════

std::string I18n::interpolate(const std::string& tmpl, const Args& args) {
    if (args.empty() || tmpl.find('{') == std::string::npos) {
        return tmpl;
    }

    std::string out;
    out.reserve(tmpl.size() + 16);

    for (size_t i = 0; i < tmpl.size();) {
        if (tmpl[i] == '{') {
            size_t close = tmpl.find('}', i + 1);
            if (close != std::string::npos) {
                std::string name = tmpl.substr(i + 1, close - i - 1);
                auto it = args.find(name);
                if (it != args.end()) {
                    out += it->second;
                } else {
                    // Unknown placeholder — keep it verbatim for debuggability
                    out += tmpl.substr(i, close - i + 1);
                }
                i = close + 1;
                continue;
            }
        }
        out += tmpl[i++];
    }
    return out;
}

// ═══════════════════════════════════════════════════════════════
// Overrides
// ═══════════════════════════════════════════════════════════════

void I18n::setOverride(Locale loc, const std::string& key, const std::string& value,
                       ContentFormat format) {
    // MD4C runs before taking the translation mutex, then never on this
    // template's send-time hot path.
    TemplateValue prepared = prepareTemplate(value, format);
    std::lock_guard<std::mutex> lock(mutex_);
    overrides_[loc][key] = std::move(prepared);
}

void I18n::clearOverride(Locale loc, const std::string& key) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = overrides_.find(loc);
    if (it != overrides_.end()) it->second.erase(key);
}

bool I18n::hasOverride(Locale loc, const std::string& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = overrides_.find(loc);
    return it != overrides_.end() && it->second.count(key) > 0;
}

ContentFormat I18n::getOverrideFormat(Locale loc, const std::string& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = overrides_.find(loc);
    if (it == overrides_.end()) return ContentFormat::kPlainText;
    auto kt = it->second.find(key);
    return kt == it->second.end() ? ContentFormat::kPlainText : kt->second.format;
}

json I18n::defaultTemplates(Locale loc, const std::string& key) const {
    std::lock_guard<std::mutex> lock(mutex_);
    json result = json::object();
    for (const auto style : {PresentationStyle::kTraditional, PresentationStyle::kStandard, PresentationStyle::kVisual}) {
        const TemplateValue* found = nullptr;
        for (const auto locale : {loc, defaultLocale_}) {
            const auto overlay = preparedStyleBundles_.find(style);
            if (overlay != preparedStyleBundles_.end()) {
                const auto language = overlay->second.find(locale);
                if (language != overlay->second.end()) {
                    const auto entry = language->second.find(key);
                    if (entry != language->second.end()) found = &entry->second;
                }
            }
            if (!found) {
                const auto language = preparedBundles_.find(locale);
                if (language != preparedBundles_.end()) {
                    const auto entry = language->second.find(key);
                    if (entry != language->second.end()) found = &entry->second;
                }
            }
            if (found) break;
        }
        result[presentationStyleName(style)] = {{"value", found ? found->value : ""},
            {"format", contentFormatName(found ? found->format : ContentFormat::kPlainText)}};
    }
    return result;
}

std::string I18n::getDefault(Locale loc, const std::string& key, PresentationStyle style) const {
    if (style == PresentationStyle::kStandard) {
        std::lock_guard<std::mutex> lock(mutex_);
        const json* node = lookupNode(loc, key);
        if (!node && loc != defaultLocale_) node = lookupNode(defaultLocale_, key);
        return node ? node->get<std::string>() : std::string();
    }
    return defaultTemplates(loc, key)[presentationStyleName(style)]["value"].get<std::string>();
}

ContentFormat I18n::getDefaultFormat(Locale loc, const std::string& key, PresentationStyle style) const {
    if (style == PresentationStyle::kStandard) {
        std::lock_guard<std::mutex> lock(mutex_);
        const json* node = lookupNode(loc, key);
        if (!node && loc != defaultLocale_) node = lookupNode(defaultLocale_, key);
        return node ? trustedTemplateFormat(node->get<std::string>()) : ContentFormat::kPlainText;
    }
    return contentFormatFromString(defaultTemplates(loc, key)[presentationStyleName(style)]["format"].get<std::string>());
}

// ═══════════════════════════════════════════════════════════════
// Configuration
// ═══════════════════════════════════════════════════════════════

void I18n::setDefaultLocale(Locale loc) {
    std::lock_guard<std::mutex> lock(mutex_);
    defaultLocale_ = loc;
}

Locale I18n::defaultLocale() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return defaultLocale_;
}

std::vector<Locale> I18n::availableLocales() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<Locale> result;
    result.reserve(bundles_.size());
    for (const auto& [loc, _] : bundles_) result.push_back(loc);
    return result;
}

// ═══════════════════════════════════════════════════════════════
// Persona layer (骰娘人格切换)
// ═══════════════════════════════════════════════════════════════

const json* I18n::lookupPersonaNode(Locale loc, const std::string& key) const {
    // Persona bundles are flat {dotted-key → string}. No nested traversal.
    const int personaId = scopedPersonaId_.value_or(activePersonaId_);
    auto personaIt = personaBundles_.find(personaId);
    if (personaIt == personaBundles_.end()) return nullptr;
    auto it = personaIt->second.find(loc);
    if (it == personaIt->second.end() || !it->second.is_object()) return nullptr;
    auto kit = it->second.find(key);
    if (kit == it->second.end()) return nullptr;
    return kit->is_string() ? &(*kit) : nullptr;
}

ContentFormat I18n::lookupPersonaFormat(Locale loc, const std::string& key) const {
    const int personaId = scopedPersonaId_.value_or(activePersonaId_);
    auto personaIt = personaFormats_.find(personaId);
    if (personaIt == personaFormats_.end()) return ContentFormat::kPlainText;
    auto it = personaIt->second.find(loc);
    if (it == personaIt->second.end() || !it->second.is_object()) return ContentFormat::kPlainText;
    auto kit = it->second.find(key);
    if (kit == it->second.end() || !kit->is_string()) return ContentFormat::kPlainText;
    return contentFormatFromString(kit->get<std::string>());
}

void I18n::setPersona(int personaId) {
    std::lock_guard<std::mutex> lock(mutex_);
    activePersonaId_ = personaId;
    DICE_LOG_INFO("回复人格已切换至 #{}。", personaId);
}

int I18n::getActivePersonaId() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return activePersonaId_;
}

bool I18n::loadPersona() {
    // DB-driven personas: data is injected via setPersonaBundles() by
    // PersonaManager. This method is kept for API compatibility but is a no-op.
    return true;
}

void I18n::setPersonaBundles(int personaId, Locale loc, const json& bundles,
                             const json& formats) {
    if (personaId <= 0 || !bundles.is_object() || bundles.empty()) return;

    std::map<std::string, TemplateValue> prepared;
    for (auto it = bundles.begin(); it != bundles.end(); ++it) {
        if (!it.value().is_string()) continue;
        ContentFormat format = ContentFormat::kPlainText;
        if (formats.is_object()) {
            auto formatIt = formats.find(it.key());
            if (formatIt != formats.end() && formatIt->is_string())
                format = contentFormatFromString(formatIt->get<std::string>());
        }
        prepared.emplace(it.key(), prepareTemplate(it.value().get<std::string>(), format));
    }

    std::lock_guard<std::mutex> lock(mutex_);
    personaBundles_[personaId][loc] = bundles;
    personaFormats_[personaId][loc] = formats.is_object() ? formats : json::object();
    preparedPersonaBundles_[personaId][loc] = std::move(prepared);
    DICE_LOG_DEBUG("人格 #{} 的语言「{}」已缓存，共 {} 个词条。",
                  personaId, localeToString(loc), personaBundles_[personaId][loc].size());
}
void I18n::clearPersonaBundles(int personaId) {
    if (personaId <= 0) return;
    std::lock_guard<std::mutex> lock(mutex_);
    personaBundles_.erase(personaId);
    personaFormats_.erase(personaId);
    preparedPersonaBundles_.erase(personaId);
    DICE_LOG_DEBUG("人格 #{} 的旧缓存已清除。", personaId);
}

}  // namespace dice
