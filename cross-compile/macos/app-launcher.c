// Main executable of the macOS "Dice!Next App with core" bundle.
//
// Layout inside Dice!Next.app/Contents:
//   MacOS/DiceNext-Launcher   this program (CFBundleExecutable)
//   MacOS/Dice!Next           the Flutter client, unchanged
//   Resources/core/           the macOS core release, unchanged
//
// The launcher prepares the core's working directory, starts the core through
// a detached watcher, waits for the core to publish its address in .panel-url
// and then execs the client in this same process, so Launch Services, the Dock
// and the client's sandbox see one ordinary application.  The client starts
// further cores, and does all of it when the user keeps the core from starting
// with the App (.app-no-autostart).  The watcher stops every core once the
// client process exits, however it exits.

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <limits.h>
#include <mach-o/dyld.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <spawn.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/event.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

static const char *const kResources[] = {
    "web", "i18n", "decks", "card-templates", "docs", "lib", "cacert.pem", "update-mirrors.json",
};

// The App's own core works in g_state, those the user added in folders of g_added.
static char g_state[PATH_MAX];
static char g_added[PATH_MAX];

static void join(char *out, const char *dir, const char *name) {
    if (snprintf(out, PATH_MAX, "%s/%s", dir, name) >= PATH_MAX) {
        fprintf(stderr, "Path too long: %s/%s\n", dir, name);
        exit(1);
    }
}

static bool exists(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0;
}

static void alert_and_exit(const char *message) {
    fprintf(stderr, "%s\n", message);
    char script[PATH_MAX * 2];
    snprintf(script, sizeof script,
             "display alert \"Dice!Next\" message \"%s\\n\\n数据目录：%s\" as critical", message, g_state);
    char *argv[] = {"/usr/bin/osascript", "-e", script, NULL};
    pid_t pid;
    if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) == 0) {
        waitpid(pid, NULL, 0);
    }
    exit(1);
}

static int run(char *const argv[]) {
    pid_t pid;
    int status;
    if (posix_spawn(&pid, argv[0], NULL, NULL, argv, environ) != 0) return -1;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static void mkdirs(const char *path) {
    char buffer[PATH_MAX];
    snprintf(buffer, sizeof buffer, "%s", path);
    for (char *p = buffer + 1; *p; ++p) {
        if (*p != '/') continue;
        *p = '\0';
        mkdir(buffer, 0755);
        *p = '/';
    }
    if (mkdir(buffer, 0755) != 0 && errno != EEXIST) alert_and_exit("无法创建核心数据目录。");
}

// ditto merges into an existing destination, like the cp -a it replaces.
static void copy_tree(const char *from, const char *to) {
    char *argv[] = {"/usr/bin/ditto", "--noqtn", (char *)from, (char *)to, NULL};
    if (run(argv) != 0) alert_and_exit("无法复制内置核心的资源文件。");
}

static bool read_trimmed(const char *path, char *out, size_t size) {
    FILE *file = fopen(path, "r");
    if (!file) return false;
    size_t length = fread(out, 1, size - 1, file);
    fclose(file);
    out[length] = '\0';
    while (length > 0 && (out[length - 1] == '\n' || out[length - 1] == '\r' || out[length - 1] == ' ')) {
        out[--length] = '\0';
    }
    return true;
}

// The core's data and resources are resolved from its working directory. Keep
// that directory outside the bundle so the signed bundle is never modified, and
// refresh only the shipped resources when the bundled core changes.
static void prepare_state(const char *core) {
    char from[PATH_MAX], to[PATH_MAX];
    join(to, g_state, "data");
    if (!exists(to)) {
        join(from, core, "data");
        copy_tree(from, to);
    }

    char bundled[128] = "", installed[128] = "";
    join(from, core, ".bundle-version");
    if (!read_trimmed(from, bundled, sizeof bundled) || bundled[0] == '\0') {
        alert_and_exit("内置核心缺少版本标记，安装包可能不完整。");
    }
    join(to, g_state, ".bundle-version");
    read_trimmed(to, installed, sizeof installed);
    char index[PATH_MAX];
    join(index, g_state, "web/dist/index.html");
    if (strcmp(bundled, installed) == 0 && exists(index)) return;

    for (size_t i = 0; i < sizeof kResources / sizeof kResources[0]; ++i) {
        join(from, core, kResources[i]);
        if (!exists(from)) continue;
        join(to, g_state, kResources[i]);
        copy_tree(from, to);
    }
    join(to, g_state, ".bundle-version");
    FILE *file = fopen(to, "w");
    if (!file || fprintf(file, "%s\n", bundled) < 0 || fclose(file) != 0) {
        alert_and_exit("无法写入核心数据目录。");
    }
}

static bool panel_url(char *out, size_t size) {
    char path[PATH_MAX];
    join(path, g_state, ".panel-url");
    if (!read_trimmed(path, out, size)) return false;
    static const char prefix[] = "http://127.0.0.1:";
    size_t length = strlen(out);
    if (strncmp(out, prefix, sizeof prefix - 1) != 0 || length < sizeof prefix + 1 || out[length - 1] != '/') {
        return false;
    }
    for (size_t i = sizeof prefix - 1; i < length - 1; ++i) {
        if (out[i] < '0' || out[i] > '9') return false;
    }
    return true;
}

static void sleep_ms(long ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&ts, &ts) != 0 && errno == EINTR) {
    }
}

// After a crash or a reboot a recorded number may belong to another program.
static bool is_core(pid_t pid) {
    char path[PROC_PIDPATHINFO_MAXSIZE];
    if (pid <= 0 || proc_pidpath(pid, path, sizeof path) <= 0) return false;
    static const char name[] = "/dice-next-server";
    size_t length = strlen(path);
    return length >= sizeof name - 1 && strcmp(path + length - (sizeof name - 1), name) == 0;
}

// Collects the core recorded in dir, which is a core's working directory.
static size_t recorded_core(const char *dir, pid_t *cores, size_t count, size_t limit) {
    char path[PATH_MAX], text[64];
    if (snprintf(path, sizeof path, "%s/.core.pid", dir) >= (int)sizeof path) return count;
    if (count >= limit || !read_trimmed(path, text, sizeof text)) return count;
    pid_t pid = (pid_t)strtol(text, NULL, 10);
    if (is_core(pid)) cores[count++] = pid;
    return count;
}

// Stops all cores of this App side by side.
static void stop_cores(void) {
    pid_t cores[256];
    const size_t limit = sizeof cores / sizeof cores[0];
    size_t count = recorded_core(g_state, cores, 0, limit);
    DIR *added = opendir(g_added);
    if (added) {
        for (struct dirent *entry; (entry = readdir(added)) != NULL;) {
            char dir[PATH_MAX];
            if (entry->d_name[0] == '.') continue;
            if (snprintf(dir, sizeof dir, "%s/%s", g_added, entry->d_name) >= (int)sizeof dir) continue;
            count = recorded_core(dir, cores, count, limit);
        }
        closedir(added);
    }
    for (size_t i = 0; i < count; ++i) kill(cores[i], SIGTERM);
    for (int attempt = 0; attempt < 100; ++attempt) {
        while (waitpid(-1, NULL, WNOHANG) > 0) {
        }
        bool alive = false;
        for (size_t i = 0; i < count; ++i) alive = alive || is_core(cores[i]);
        if (!alive) return;
        sleep_ms(100);
    }
    for (size_t i = 0; i < count; ++i) {
        if (is_core(cores[i])) kill(cores[i], SIGKILL);
    }
}

static void write_core_pid(pid_t core) {
    char path[PATH_MAX];
    join(path, g_state, ".core.pid");
    FILE *file = fopen(path, "w");
    if (!file) return;
    fprintf(file, "%ld\n", (long)core);
    fclose(file);
}

static void clear_core_pid_if_matching(pid_t core) {
    char path[PATH_MAX], text[64];
    join(path, g_state, ".core.pid");
    if (!read_trimmed(path, text, sizeof text)) return;
    char expected[64];
    snprintf(expected, sizeof expected, "%ld", (long)core);
    if (strcmp(text, expected) == 0) unlink(path);
}

static pid_t start_core(const char *server) {
    setenv("DICENEXT_APP_MANAGED", "1", 1);
    unsetenv("DICENEXT_BUNDLED_CORE_URL");

    posix_spawn_file_actions_t actions;
    posix_spawnattr_t attributes;
    posix_spawn_file_actions_init(&actions);
    posix_spawnattr_init(&attributes);
    posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
    posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
    posix_spawn_file_actions_addopen(&actions, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&actions, 2, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addchdir_np(&actions, g_state);
    char *argv[] = {(char *)server, NULL};
    pid_t core;
    if (posix_spawn(&core, server, &actions, &attributes, argv, environ) != 0) return -1;
    write_core_pid(core);
    return core;
}

// Runs in a grandchild of the launcher (reparented to launchd, so it never
// lingers as a zombie of the client) until the client has exited and all cores
// have stopped.  Starts the core unless server is null, and holds `ready` open
// until that core exits.
static void watch(pid_t app, const char *server, int ready) {
    signal(SIGHUP, SIG_IGN);
    signal(SIGINT, SIG_IGN);
    pid_t core = server ? start_core(server) : -1;
    if (core < 0) close(ready);

    int queue = kqueue();
    struct kevent event;
    EV_SET(&event, app, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    bool watching = queue >= 0 && kevent(queue, &event, 1, NULL, 0, NULL) == 0;
    if (watching && core > 0) {
        EV_SET(&event, core, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
        // Fails when the core is gone already.
        if (kevent(queue, &event, 1, NULL, 0, NULL) != 0) {
            waitpid(core, NULL, 0);
            clear_core_pid_if_matching(core);
            close(ready);
        }
    }
    while (watching) {
        int count = kevent(queue, NULL, 0, &event, 1, NULL);
        if (count < 0 && errno == EINTR) continue;
        if (count != 1 || (pid_t)event.ident == app) break;
        // The client may start this core again, and others.
        waitpid(core, NULL, 0);
        clear_core_pid_if_matching(core);
        close(ready);
    }
    stop_cores();
    if (core > 0) clear_core_pid_if_matching(core);
    _exit(0);
}

static void run_client(char *client, char *argv[], const char *server) {
    setenv("DICENEXT_BUNDLED_CORE_STATE_DIR", g_state, 1);
    setenv("DICENEXT_BUNDLED_CORE_BIN", server, 1);
    argv[0] = client;
    execv(client, argv);
    alert_and_exit("无法启动 Dice!Next 客户端。");
}

int main(int argc, char *argv[]) {
    (void)argc;
    char raw[PATH_MAX], self[PATH_MAX];
    uint32_t size = sizeof raw;
    if (_NSGetExecutablePath(raw, &size) != 0 || !realpath(raw, self)) {
        alert_and_exit("无法确定程序所在位置。");
    }
    char macos[PATH_MAX], contents[PATH_MAX], core[PATH_MAX], server[PATH_MAX], client[PATH_MAX];
    snprintf(macos, sizeof macos, "%s", self);
    *strrchr(macos, '/') = '\0';
    snprintf(contents, sizeof contents, "%s", macos);
    *strrchr(contents, '/') = '\0';
    join(core, contents, "Resources/core");
    join(server, core, "dice-next-server");
    join(client, macos, "Dice!Next");

    const struct passwd *user = getpwuid(getuid());
    if (!user || !user->pw_dir) alert_and_exit("无法确定用户主目录。");
    char support[PATH_MAX];
    join(support, user->pw_dir, "Library/Application Support/DiceNext");
    join(g_state, support, "Core");
    join(g_added, support, "Cores");
    mkdirs(g_state);

    // The lock stays with the client after exec and with the watcher until the
    // core has stopped, so a second copy cannot start while either still runs.
    char lock_path[PATH_MAX];
    join(lock_path, g_state, ".app-instance.lock");
    int lock = open(lock_path, O_RDWR | O_CREAT, 0644);
    if (lock < 0) alert_and_exit("无法写入核心数据目录。");
    // A relaunch right after quitting (an App update, or the user reopening
    // it) finds the previous core still stopping; give it time to finish.
    int attempts = 0;
    while (flock(lock, LOCK_EX | LOCK_NB) != 0) {
        if (++attempts > 150) alert_and_exit("Dice!Next 已在运行，或上一次的内置核心仍在关闭中。");
        usleep(100 * 1000);
    }

    prepare_state(core);
    char url_path[PATH_MAX];
    join(url_path, g_state, ".panel-url");
    unlink(url_path);
    char manual_path[PATH_MAX];
    join(manual_path, g_state, ".app-no-autostart");
    const bool autostart = !exists(manual_path);

    int ready[2];
    if (pipe(ready) != 0) alert_and_exit("无法启动内置核心。");
    fcntl(ready[0], F_SETFD, FD_CLOEXEC);
    fcntl(ready[1], F_SETFD, FD_CLOEXEC);
    pid_t app = getpid();
    pid_t child = fork();
    if (child < 0) alert_and_exit("无法启动内置核心。");
    if (child == 0) {
        close(ready[0]);
        if (fork() == 0) watch(app, autostart ? server : NULL, ready[1]);
        _exit(0);
    }
    close(ready[1]);
    waitpid(child, NULL, 0);

    if (!autostart) {
        close(ready[0]);
        unsetenv("DICENEXT_BUNDLED_CORE_URL");
        run_client(client, argv, server);
    }
    char url[256];
    for (int attempt = 0; attempt < 200; ++attempt) {
        if (panel_url(url, sizeof url)) {
            close(ready[0]);
            setenv("DICENEXT_BUNDLED_CORE_URL", url, 1);
            run_client(client, argv, server);
        }
        // The watcher holds the write end until the core exits; EOF means the
        // core stopped before it published its address.
        struct pollfd poller = {ready[0], POLLIN, 0};
        if (poll(&poller, 1, 100) > 0) {
            char byte;
            if (read(ready[0], &byte, 1) <= 0) break;
        }
    }
    alert_and_exit("内置的 Dice!Next 核心未能启动。");
}
