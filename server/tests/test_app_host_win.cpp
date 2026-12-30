#include "test_framework.h"
#include "platform/app_host_win.h"

TEST(AppHostWin, ManagedRelaunchUsesNoWindowAndStandaloneOpensNewConsole) {
    ASSERT_EQ(dice::app_host::relaunchCreationFlags(true),
              dice::app_host::kWinCreateNoWindow);
    ASSERT_EQ(dice::app_host::relaunchCreationFlags(false),
              dice::app_host::kWinCreateNewConsole);
}

TEST(AppHostWin, ManagedLauncherStartUsesNoWindowWithoutInheritingConsoleHandles) {
    ASSERT_EQ(dice::app_host::launchCoreCreationFlags(true),
              dice::app_host::kWinCreateNoWindow);
    ASSERT_FALSE(dice::app_host::launchCoreInheritHandles(true));

    ASSERT_EQ(dice::app_host::launchCoreCreationFlags(false), 0u);
    ASSERT_TRUE(dice::app_host::launchCoreInheritHandles(false));
}

#ifdef _WIN32
#include "platform/autostart_win.h"
#include <filesystem>
#include <fstream>

TEST(AppHostWin, AutostartRegistersTheLauncherOfAPackage) {
    namespace fs = std::filesystem;
    using dice::autostart_detail::entryFor;
    const auto root = fs::temp_directory_path() / ("dice-autostart-" + std::to_string(GetCurrentProcessId()));
    fs::create_directories(root / "app");
    const auto core = root / "app" / "dice-next-core.exe";
    std::ofstream(core).put('x');
    // A build tree has no launcher.
    ASSERT_TRUE(entryFor(core, false, L"", L"").command == L"\"" + core.wstring() + L"\"");
    std::ofstream(root / "dice-next.exe").put('x');
    const auto packaged = entryFor(core, false, L"", L"");
    fs::remove_all(root);
    ASSERT_TRUE(packaged.name == L"DiceNext");
    ASSERT_TRUE(packaged.command == L"\"" + (root / "dice-next.exe").wstring() + L"\"");
}

TEST(AppHostWin, AutostartOfAManagedCoreIsThatOfTheApp) {
    using namespace dice::autostart_detail;
    const std::filesystem::path core = L"C:\\Dice\\core\\app\\dice-next-core.exe";
    const std::wstring command = L"\"C:\\Dice\\DiceNext-App.exe\" --tray";
    const auto entry = entryFor(core, true, command, L"C:\\Dice\\DiceNext-App.exe");
    ASSERT_TRUE(entry.name == L"DiceNextApp");
    ASSERT_TRUE(entry.command == command);
    // An older App only tells where it is.
    ASSERT_TRUE(sameProgram(entryFor(core, true, L"", L"c:\\dice\\DiceNext-App.exe").command, command));
    // Without either there is nothing to register: never the core itself.
    ASSERT_TRUE(entryFor(core, true, L"", L"").command.empty());
    ASSERT_FALSE(sameProgram(L"", L""));
    ASSERT_FALSE(sameProgram(command, L"\"C:\\Other\\DiceNext-App.exe\" --tray"));
}
#endif
