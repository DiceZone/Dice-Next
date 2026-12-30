#include "tray_posix.h"

#include "../common/logger.h"
#include "posix_update.h"
#include "tray_settings.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <spawn.h>
#include <string_view>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

extern char** environ;

namespace dice {
namespace {

std::mutex g_mutex;          // guards g_connection and g_tooltip
int g_connection = -1;
std::string g_tooltip;
uint16_t g_port = 0;
std::atomic<bool> g_shown{false};

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;   // SO_NOSIGPIPE is set instead
#endif

bool sendAll(int fd, std::string_view text) {
    while (!text.empty()) {
        const ssize_t written = ::send(fd, text.data(), text.size(), kSendFlags);
        if (written < 0 && errno == EINTR) continue;
        if (written <= 0) return false;
        text.remove_prefix(static_cast<size_t>(written));
    }
    return true;
}

bool desktopSession() {
    // Someone who logged in over SSH does not sit at the desktop of this machine.
    if (std::getenv("SSH_CONNECTION")) return false;
#ifndef __APPLE__   // the helper finds out
    const auto set = [](const char* name) {
        const char* value = std::getenv(name);
        return value && *value;
    };
    if (!set("DISPLAY") && !set("WAYLAND_DISPLAY")) return false;
#endif
    return true;
}

/// Closing the terminal sends SIGHUP. With the icon shown the core stays
/// reachable without the terminal, otherwise it ends as before.
void outliveTerminal(bool outlive) {
    static struct sigaction previous{};
    static bool active = false;
    if (outlive == active) return;
    active = outlive;
    struct sigaction ignore{};
    ignore.sa_handler = SIG_IGN;
    ::sigaction(SIGHUP, outlive ? &ignore : &previous, outlive ? &previous : nullptr);
}

void followHelper(int connection, pid_t helper, const std::function<void()>& onExit) {
    std::string pending;
    char chunk[128];
    while (true) {
        const ssize_t size = ::read(connection, chunk, sizeof(chunk));
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) break;
        pending.append(chunk, static_cast<size_t>(size));
        for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1)) {
            const auto line = pending.substr(0, end);
            if (line == "quit") onExit();
            if (line != "shown" && line != "hidden") continue;
            const bool shown = line == "shown";
            if (shown && !g_shown)
                DICE_LOG_INFO_M("系统", "已显示托盘图标：关闭终端窗口后程序继续运行，可从托盘菜单退出。");
            outliveTerminal(shown);
            g_shown = shown;
        }
    }
    outliveTerminal(false);
    g_shown = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_connection = -1;
    }
    ::close(connection);
    while (::waitpid(helper, nullptr, 0) < 0 && errno == EINTR) {}
}

}  // namespace

void startSystemTray(uint16_t port, std::function<void()> onExit, bool, const std::string& text) {
    g_port = port;
    updateSystemTrayText(text);
    if (!desktopSession()) return;

    int ends[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM, 0, ends) != 0) return;
    for (const int end : ends) {
        ::fcntl(end, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
        const int on = 1;
        ::setsockopt(end, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    }

    const std::string program = update::posix::executablePath().string();
    const std::string portText = std::to_string(port);
    const std::string folder = std::filesystem::current_path().string();
    char* arguments[] = {const_cast<char*>(program.c_str()), const_cast<char*>(kTrayHelperArgument),
                         const_cast<char*>(portText.c_str()), const_cast<char*>(folder.c_str()), nullptr};
    posix_spawn_file_actions_t actions;
    ::posix_spawn_file_actions_init(&actions);
    ::posix_spawn_file_actions_adddup2(&actions, ends[1], STDIN_FILENO);
    ::posix_spawn_file_actions_adddup2(&actions, ends[1], STDOUT_FILENO);
    // A process group of its own: Ctrl+C and closing the terminal are for the core.
    posix_spawnattr_t attributes;
    ::posix_spawnattr_init(&attributes);
    ::posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
    ::posix_spawnattr_setpgroup(&attributes, 0);
    pid_t helper = -1;
    const int error = ::posix_spawn(&helper, program.c_str(), &actions, &attributes, arguments, environ);
    ::posix_spawnattr_destroy(&attributes);
    ::posix_spawn_file_actions_destroy(&actions);
    ::close(ends[1]);
    if (error != 0) {
        ::close(ends[0]);
        return;
    }
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_connection = ends[0];
        sendAll(g_connection, "text " + g_tooltip + "\n");
    }
    std::thread([connection = ends[0], helper, onExit = std::move(onExit)] {
        followHelper(connection, helper, onExit);
    }).detach();
}

void updateSystemTrayText(const std::string& text) {
    std::string normalized, error;
    if (!tray_settings::normalize(text, normalized, error)) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    g_tooltip = tray_settings::tooltip(normalized, g_port);
    if (g_connection >= 0) sendAll(g_connection, "text " + g_tooltip + "\n");
}

bool systemTrayShown() { return g_shown; }

int runTrayHelper(int argc, char* argv[]) {
    if (argc != 4) return 2;
    // Files of the core that were open without close-on-exec.
    for (int fd = STDERR_FILENO + 1; fd < 1024; ++fd) ::close(fd);
#ifndef __APPLE__
    // The browser and the file manager must not load the libraries of this package.
    const char* original = std::getenv("DICENEXT_MANAGER_LIBRARY_PATH");
    if (original && *original) ::setenv("LD_LIBRARY_PATH", original, 1);
    else ::unsetenv("LD_LIBRARY_PATH");
#endif
    return tray_detail::runTrayIcon(static_cast<uint16_t>(std::atoi(argv[2])), argv[3]);
}

namespace tray_detail {

bool readTooltip(std::string& tooltip, bool& changed) {
    static std::string pending;
    char chunk[256];
    ssize_t size;
    do { size = ::read(STDIN_FILENO, chunk, sizeof(chunk)); } while (size < 0 && errno == EINTR);
    if (size <= 0) return false;
    pending.append(chunk, static_cast<size_t>(size));
    changed = false;
    for (size_t end; (end = pending.find('\n')) != std::string::npos; pending.erase(0, end + 1)) {
        if (pending.compare(0, 5, "text ") != 0) continue;
        tooltip = pending.substr(5, end - 5);
        changed = true;
    }
    return true;
}

void tellCore(const char* line) { sendAll(STDOUT_FILENO, std::string(line) + "\n"); }

}  // namespace tray_detail
}  // namespace dice
