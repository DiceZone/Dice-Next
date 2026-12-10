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
