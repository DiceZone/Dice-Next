#include "dice_engine.h"
#include "../../common/logger.h"

#include <random>

namespace dice {

namespace {
const char* providerLabel(secure_random::Provider provider) {
    switch (provider) {
    case secure_random::Provider::OpenSSL: return "OpenSSL 安全随机";
    case secure_random::Provider::Hardware: return "CPU 硬件熵源（RDSEED，混合系统随机）";
    case secure_random::Provider::Pseudo: return "应急伪随机（xoshiro256**）";
    default: return "操作系统安全随机";
    }
}
// Runs only when the provider changes, so a broken entropy interface logs once
// instead of on every roll.
void onRandomProviderChange(secure_random::Source requested, secure_random::Provider,
                            secure_random::Provider current) {
    const bool intended = (requested == secure_random::Source::OpenSSL && current == secure_random::Provider::OpenSSL)
        || (requested == secure_random::Source::Hardware && current == secure_random::Provider::Hardware)
        || (requested == secure_random::Source::System && current == secure_random::Provider::System);
    if (intended) DICE_LOG_INFO_M("掷骰", "随机源：正在使用{}。", providerLabel(current));
    else DICE_LOG_WARN_M("掷骰", "随机源：所选来源暂不可用，已自动改用{}；掷骰继续进行，来源恢复后自动切回。",
                         providerLabel(current));
}
} // namespace

DiceEngine::DiceEngine(ConfigManager& configMgr)
    : expression_([this](int sides) { return this->rollOneDie(sides); })
    , configMgr_(configMgr) {
    reloadRandomSource();
    configMgr_.onConfigChanged([this]() { reloadRandomSource(); });
}

DiceResult DiceEngine::roll(const std::string& expression, const DiceExpressionOptions& options) {
    std::lock_guard<std::mutex> lock(mutex_);
    DICE_LOG_DEBUG("正在计算掷骰表达式「{}」。", expression);

    DiceResult result = expression_.evaluate(expression, options);
    // DEBUG, not WARN: the caller routinely retries via the OneDice fallback
    // engine (kh/kl, 骰池, etc.), so a first-try miss is expected,
    // not an error. The real user-facing failure is reported by the caller.
    if (!result.ok()) DICE_LOG_DEBUG("当前引擎未能解析表达式，将尝试 OneDice 回退：{}", result.error);
    return result;
}

int DiceEngine::rollOneDie(int sides) {
    if (sides < 1) sides = 1;
    std::uniform_int_distribution<int> dist(1, sides);
    return dist(rng_);
}

void DiceEngine::reloadRandomSource() {
    try {
        secure_random::setFallbackObserver(&onRandomProviderChange);
        secure_random::setSource(secure_random::parseSource(configMgr_.get<std::string>("dice/random_source", "system")));
    } catch (const std::exception& e) {
        DICE_LOG_WARN("随机源设置读取失败，继续使用原来的来源：{}", e.what());
    }
}

}  // namespace dice
