#pragma once

#include "dice_result.h"
#include "dice_expression.h"
#include "../../config/config_manager.h"

#include <random>
#include "../../common/secure_random.h"
#include <memory>
#include <string>
#include <vector>
#include <functional>
#include <mutex>

namespace dice {

/**
 * @brief Core dice-rolling engine.
 *
 * Manages:
 *   - Random number generation (operating-system/OpenSSL secure randomness)
 *   - Dice expression parsing and evaluation (via DiceExpression)
 *   - Hot-reload: registers a ConfigManager callback that re-reads
 *     "dice/random_source".
 *
 * Success grades are judged by the command router, not here.
 *
 * Thread-safety: one engine is shared by every adapter thread, the
 * HTTP API, plugins and the AI worker. The expression parser keeps
 * its token cursor in members, so roll() serializes on an internal mutex.
 */
class DiceEngine {
public:
    /**
     * @brief Construct the engine and register a hot-reload
     *        callback on the given ConfigManager.
     *
     * @param configMgr  The application ConfigManager.
     */
    explicit DiceEngine(ConfigManager& configMgr);

    /**
     * @brief Parse and roll a dice expression.
     *
     * Supports: XdY, XdY+N, XdY-N, (expr)dY, N, etc.
     *
     * @param expression  Raw expression string (e.g., "2d6+3").
     * @return DiceResult with full roll details.
     */
    DiceResult roll(const std::string& expression, const DiceExpressionOptions& options = {});

private:
    void reloadRandomSource();

    // Returns a random int in [1, sides]
    int rollOneDie(int sides);

    secure_random::Engine rng_;
    std::mutex mutex_;
    DiceExpression expression_;
    ConfigManager& configMgr_;
};

}  // namespace dice
