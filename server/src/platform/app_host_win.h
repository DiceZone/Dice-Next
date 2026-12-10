#pragma once
// ─── Dice!Next — core started by the Dice!Next App (Windows) ───────────
// The desktop App can ship with the core and start it itself.  It then owns
// the tray icon and tells the core to shut down through a named event whose
// name it passes in DICENEXT_APP_STOP_EVENT.  The variable is inherited by a
// core the launcher restarts after an update, so that core is stopped the
// same way.

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>

#ifdef _WIN32
#include <windows.h>
#include <thread>
#endif

namespace dice::app_host {

// Win32 process creation flags kept cross-platform so tests on macOS/Linux
// verify the exact Windows relaunch policy as well.
inline constexpr uint32_t kWinCreateNewConsole = 0x00000010u;
inline constexpr uint32_t kWinCreateNoWindow = 0x08000000u;

#ifdef _WIN32
static_assert(kWinCreateNewConsole == CREATE_NEW_CONSOLE);
static_assert(kWinCreateNoWindow == CREATE_NO_WINDOW);
#endif

/// Creation flags used when dice-next-core.exe spawns dice-next.exe --after <pid>.
/// App-managed cores relaunch silently so updates/restarts never flash or leak a
/// standalone console window; standalone cores still open a fresh console.
inline constexpr uint32_t relaunchCreationFlags(bool appManaged) noexcept {
    return appManaged ? kWinCreateNoWindow : kWinCreateNewConsole;
}

/// Creation flags used when dice-next.exe launches app\dice-next-core.exe.
inline constexpr uint32_t launchCoreCreationFlags(bool appManaged) noexcept {
    return appManaged ? kWinCreateNoWindow : 0u;
}

/// Whether dice-next.exe lets dice-next-core.exe inherit launcher handles.
/// App-managed launches keep handles isolated so the core cannot inherit a
/// leaked console handle from an older launcher.
inline constexpr bool launchCoreInheritHandles(bool appManaged) noexcept {
    return !appManaged;
}

#ifdef _WIN32
inline std::wstring stopEventName() {
    wchar_t buffer[256];
    const DWORD length = GetEnvironmentVariableW(L"DICENEXT_APP_STOP_EVENT", buffer, 256);
    if (length == 0 || length >= 256) return {};
    return std::wstring(buffer, length);
}

/// Whether the Dice!Next App started this core.
inline bool managed() { return !stopEventName().empty(); }

/// Detaches any Windows console attached to an App-managed process (for example
/// during the first upgrade from an older core that relaunched with
/// CREATE_NEW_CONSOLE). Redirected pipe/file streams are left untouched.
inline void detachManagedConsole() noexcept {
    if (!managed()) return;
    HWND consoleWindow = GetConsoleWindow();
    if (!consoleWindow) return;
    ShowWindow(consoleWindow, SW_HIDE);
    const auto needsNul = [](DWORD stdHandleId) noexcept {
        HANDLE h = GetStdHandle(stdHandleId);
        if (h == nullptr || h == INVALID_HANDLE_VALUE) return true;
        const DWORD type = GetFileType(h);
        return type == FILE_TYPE_CHAR || type == FILE_TYPE_UNKNOWN;
    };
    const bool resetIn = needsNul(STD_INPUT_HANDLE);
    const bool resetOut = needsNul(STD_OUTPUT_HANDLE);
    const bool resetErr = needsNul(STD_ERROR_HANDLE);
    FreeConsole();
    FILE* nul = nullptr;
    if (resetIn) (void)freopen_s(&nul, "NUL", "r", stdin);
    if (resetOut) (void)freopen_s(&nul, "NUL", "w", stdout);
    if (resetErr) (void)freopen_s(&nul, "NUL", "w", stderr);
}

/// Calls @p onStop once the App signals the stop event.  Returns false when
/// the core was not started by the App or the event cannot be opened.
inline bool watchStop(std::function<void()> onStop) {
    const std::wstring name = stopEventName();
    if (name.empty()) return false;
    HANDLE event = OpenEventW(SYNCHRONIZE, FALSE, name.c_str());
    if (!event) return false;
    std::thread([event, onStop = std::move(onStop)] {
        if (WaitForSingleObject(event, INFINITE) == WAIT_OBJECT_0) onStop();
        CloseHandle(event);
    }).detach();
    return true;
}
#else
inline bool managed() {
#if defined(__ANDROID__)
    return false;
#else
    const char* flag = std::getenv("DICENEXT_APP_MANAGED");
    return flag && std::string(flag) == "1";
#endif
}
inline void detachManagedConsole() noexcept {}
inline bool watchStop(std::function<void()>) { return false; }
#endif

}  // namespace dice::app_host
