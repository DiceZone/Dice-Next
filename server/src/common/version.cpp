#include "version.h"

#ifndef DICE_VERSION_STRING
#define DICE_VERSION_STRING "3.0.0"   // fallback; normally set by CMake
#endif

#ifndef DICE_PRERELEASE
#define DICE_PRERELEASE 1
#endif
#ifndef DICE_RELEASE_CHANNEL
#define DICE_RELEASE_CHANNEL "legacy-beta"
#endif

namespace dice {

std::string versionString() { return DICE_VERSION_STRING; }
bool isPrerelease() { return DICE_PRERELEASE != 0; }
std::string releaseTag() {
    const auto version = "v" + versionString();
    if (!isPrerelease()) return version;
    const std::string channel = DICE_RELEASE_CHANNEL;
    const auto build = std::to_string(buildNumber());
    return channel == "legacy-beta" ? version + "-beta." + build
                                     : version + "-" + channel + "(" + build + ")";
}

std::string compilerString() {
#if defined(_MSC_VER)
    // _MSC_VER e.g. 1944 → "MSVC 19.44"
    int v = _MSC_VER;
    std::string minor = std::to_string(v % 100);
    if (minor.size() < 2) minor = "0" + minor;
    return "MSVC " + std::to_string(v / 100) + "." + minor;
#elif defined(__clang__)
    // __clang_version__ on NDK/Apple includes a git URL or (clang-xxxx) suffix;
    // .bot would then leak a link plus a hash. Same major.minor.patch as GNUC.
    return "Clang " + std::to_string(__clang_major__) + "." +
           std::to_string(__clang_minor__) + "." + std::to_string(__clang_patchlevel__);
#elif defined(__GNUC__)
    return "GNUC " + std::to_string(__GNUC__) + "." +
           std::to_string(__GNUC_MINOR__) + "." + std::to_string(__GNUC_PATCHLEVEL__);
#else
    return "Unknown";
#endif
}

std::string platformDisplay(const std::string& p) {
    if (p == "onebot_v11") return "OnebotV11";
    if (p == "milky")      return "Milky";
    if (p == "discord")    return "Discord";
    return p.empty() ? "Unknown" : p;
}

std::string botBanner(const std::string& platform, const std::string& defaultLocale,
                      const std::vector<std::string>& expressionEngines) {
    std::string num = std::to_string(buildNumber());
    while (num.size() < 3) num = "0" + num;   // zero-pad to 3 digits → (001)
    const std::string author = defaultLocale == "zh" || defaultLocale.rfind("zh-", 0) == 0 || defaultLocale.rfind("zh_", 0) == 0
        ? "希亚" : "ShiaNyaa";
    std::string compatibility;
    for (const auto& engine : expressionEngines) {
        const std::string name = engine == "onedice" ? "OneDice V1" : engine == "dicescript" ? "DiceScript" : "";
        if (name.empty()) continue;
        if (!compatibility.empty()) compatibility += " & ";
        compatibility += name;
    }
    compatibility = compatibility.empty() ? "Dice!Next Native" : compatibility + " Compatible";
    const std::string channel = DICE_RELEASE_CHANNEL;
    const auto displayVersion = !isPrerelease() ? versionString()
        : channel == "legacy-beta" ? versionString() + "(" + num + ")"
        : releaseTag().substr(1);
    return "Dice!Next By DiceZone/" + author + " Ver " + displayVersion + "\n[" +
           compilerString() + " " + buildTime() + " For Adapter/" +
           platformDisplay(platform) + "]\n" + compatibility;
}

}  // namespace dice
