#pragma once
// ─── Dice!Next — 开机自启动（Windows 当前用户）────────────────
// 写/删 HKCU\Software\Microsoft\Windows\CurrentVersion\Run 的值。
// 独立运行的核心登记安装包的启动器 dice-next.exe，不能登记 app\dice-next-core.exe：
// 后者靠启动器提供工作目录和依赖目录，由 Windows 直接启动会找不到数据而退出。
// 由 App 管理的核心登记 App：App 再按各核心的「随 App 启动」启动它们。
// Windows 实现 + 其它平台 no-op。

#include <string>

#if defined(_WIN32)
#include <windows.h>
#include <filesystem>
#include <vector>
#include "app_host_win.h"

namespace dice {

namespace autostart_detail {
inline constexpr wchar_t runKey[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

struct Entry {
    std::wstring name;
    std::wstring command;
};

inline std::wstring environment(const wchar_t* name) {
    std::vector<wchar_t> buffer(32768);
    const DWORD length = GetEnvironmentVariableW(name, buffer.data(), static_cast<DWORD>(buffer.size()));
    return length && length < buffer.size() ? std::wstring(buffer.data(), length) : std::wstring();
}

inline std::filesystem::path executable() {
    std::vector<wchar_t> buffer(32768);
    const DWORD length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    return length && length < buffer.size() ? std::filesystem::path(std::wstring(buffer.data(), length))
                                            : std::filesystem::path();
}

inline std::wstring quoted(const std::filesystem::path& path) { return L"\"" + path.wstring() + L"\""; }

/// What Windows should start for a core at @p core. @p managed: the App runs it,
/// @p appCommand is the App's own entry, @p appLauncher the file the user starts.
inline Entry entryFor(const std::filesystem::path& core, bool managed, const std::wstring& appCommand,
                      const std::filesystem::path& appLauncher) {
    if (managed) {
        if (!appCommand.empty()) return {L"DiceNextApp", appCommand};
        // An App from before it had an entry of its own.
        return {L"DiceNextApp", appLauncher.empty() ? std::wstring() : quoted(appLauncher)};
    }
    std::error_code ec;
    const auto launcher = core.parent_path().parent_path() / L"dice-next.exe";
    return {L"DiceNext", quoted(std::filesystem::is_regular_file(launcher, ec) ? launcher : core)};
}

inline Entry entry() {
    return entryFor(executable(), app_host::managed(), environment(L"DICENEXT_APP_AUTOSTART"),
                    environment(L"DICENEXT_APP_LAUNCHER"));
}

inline std::wstring registered(const std::wstring& name) {
    std::vector<wchar_t> buffer(32768);
    DWORD bytes = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
    return RegGetValueW(HKEY_CURRENT_USER, runKey, name.c_str(), RRF_RT_REG_SZ, nullptr, buffer.data(), &bytes) ==
            ERROR_SUCCESS ? std::wstring(buffer.data()) : std::wstring();
}

/// Whether both commands start the same program, whatever its arguments.
inline bool sameProgram(const std::wstring& a, const std::wstring& b) {
    const auto program = [](const std::wstring& command) {
        const auto end = command.find(L'"', 1);
        return command.starts_with(L'"') && end != std::wstring::npos ? command.substr(1, end - 1) : command;
    };
    return !a.empty() && !b.empty() &&
        CompareStringOrdinal(program(a).c_str(), -1, program(b).c_str(), -1, TRUE) == CSTR_EQUAL;
}
}  // namespace autostart_detail

inline bool isAutostartEnabled() {
    const auto entry = autostart_detail::entry();
    return autostart_detail::sameProgram(autostart_detail::registered(entry.name), entry.command);
}

inline bool setAutostart(bool enable) {
    const auto entry = autostart_detail::entry();
    if (!enable) {
        const LSTATUS status = RegDeleteKeyValueW(HKEY_CURRENT_USER, autostart_detail::runKey, entry.name.c_str());
        return status == ERROR_SUCCESS || status == ERROR_FILE_NOT_FOUND;
    }
    return !entry.command.empty() &&
        RegSetKeyValueW(HKEY_CURRENT_USER, autostart_detail::runKey, entry.name.c_str(), REG_SZ,
                        entry.command.c_str(),
                        static_cast<DWORD>((entry.command.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
}

/// Earlier versions registered dice-next-core.exe itself, which cannot start
/// that way. Points such an entry of this installation to the launcher.
inline void repairAutostart() {
    if (app_host::managed()) return;   // the App takes over the entries of its cores
    if (autostart_detail::sameProgram(autostart_detail::registered(L"DiceNext"),
                                      autostart_detail::quoted(autostart_detail::executable())))
        setAutostart(true);
}

}  // namespace dice

#else
namespace dice {
inline bool isAutostartEnabled() { return false; }
inline bool setAutostart(bool) { return false; }
inline void repairAutostart() {}
}
#endif
