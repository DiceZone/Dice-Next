#pragma once
// ─── Dice!Next — core started by the Dice!Next App (Windows) ───────────
// The desktop App can ship with the core and start it itself.  It then owns
// the tray icon and tells the core to shut down through a named event whose
// name it passes in DICENEXT_APP_STOP_EVENT.  The variable is inherited by a
// core the launcher restarts after an update, so that core is stopped the
// same way.

#include <functional>
#include <string>
#include <cstdlib>

#ifdef _WIN32
#include <windows.h>
#include <thread>

namespace dice::app_host {

inline std::wstring stopEventName() {
    wchar_t buffer[256];
    const DWORD length = GetEnvironmentVariableW(L"DICENEXT_APP_STOP_EVENT", buffer, 256);
    if (length == 0 || length >= 256) return {};
    return std::wstring(buffer, length);
}

/// Whether the Dice!Next App started this core.
inline bool managed() { return !stopEventName().empty(); }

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

}  // namespace dice::app_host
#else
namespace dice::app_host {
inline bool managed() {
#if defined(__ANDROID__)
    return false;
#else
    const char* flag = std::getenv("DICENEXT_APP_MANAGED");
    return flag && std::string(flag) == "1";
#endif
}
inline bool watchStop(std::function<void()>) { return false; }
}  // namespace dice::app_host
#endif
