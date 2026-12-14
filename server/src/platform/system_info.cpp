#include "system_info.h"
#include <thread>
#include <chrono>
#include <map>
#include <vector>
#include <string>
#include <string_view>
#include <fstream>
#include <sstream>
#include <mutex>
#include <cctype>
#include <cstdlib>
#include <charconv>

static constexpr double kMiB = 1024.0 * 1024.0;

// ─────────────────────────── Windows ───────────────────────────
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#include <psapi.h>
#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "advapi32.lib")

struct PageFilePages { uint64_t used = 0, total = 0; };
static BOOL CALLBACK countPageFile(LPVOID context, PENUM_PAGE_FILE_INFORMATION file, LPCWSTR) {
    auto& pages = *static_cast<PageFilePages*>(context);
    pages.used += file->TotalInUse;
    pages.total += file->TotalSize;
    return TRUE;
}

static uint64_t ftToU64(const FILETIME& ft) {
    return (static_cast<uint64_t>(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
}

// UTF-16 → UTF-8.
static std::string narrow(const wchar_t* w) {
    if (!w || !*w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return {};
    std::string s(static_cast<size_t>(n), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr) != n) return {};
    s.pop_back();
    return s;
}

static std::string regString(HKEY root, const wchar_t* sub, const wchar_t* name) {
    wchar_t buf[512]; DWORD sz = sizeof(buf);
    if (RegGetValueW(root, sub, name, RRF_RT_REG_SZ, nullptr, buf, &sz) == ERROR_SUCCESS)
        return narrow(buf);
    return {};
}
static DWORD regDword(HKEY root, const wchar_t* sub, const wchar_t* name) {
    DWORD v = 0, sz = sizeof(v);
    if (RegGetValueW(root, sub, name, RRF_RT_REG_DWORD, nullptr, &v, &sz) == ERROR_SUCCESS) return v;
    return 0;
}

// Physical core count via the processor-relationship table.
static int physicalCores() {
    DWORD len = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &len);
    if (len == 0) return 0;
    std::vector<char> buf(len);
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buf.data()), &len))
        return 0;
    int cores = 0; char* p = buf.data(); char* end = p + len;
    while (p < end) {
        auto* info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(p);
        if (info->Relationship == RelationProcessorCore) ++cores;
        p += info->Size;
    }
    return cores;
}

// Memory module speed (MHz) from SMBIOS table type 17 (Memory Device).
static int ramSpeedMhz() {
    UINT sz = GetSystemFirmwareTable('RSMB', 0, nullptr, 0);
    if (sz == 0) return 0;
    std::vector<BYTE> buf(sz);
    if (GetSystemFirmwareTable('RSMB', 0, buf.data(), sz) != sz) return 0;
    if (buf.size() <= 8) return 0;                 // 8-byte RawSMBIOSData header
    const BYTE* p = buf.data() + 8; const BYTE* end = buf.data() + buf.size();
    while (p + 4 < end) {
        BYTE type = p[0]; BYTE flen = p[1];
        if (type == 127) break;                    // end-of-table
        if (type == 17 && flen >= 0x17) {          // Memory Device
            uint16_t speed = static_cast<uint16_t>(p[0x15] | (p[0x16] << 8));
            if (speed != 0 && speed != 0xFFFF) return speed;
        }
        const BYTE* s = p + flen;                  // skip strings (double-NUL terminated)
        while (s + 1 < end && !(s[0] == 0 && s[1] == 0)) ++s;
        p = s + 2;
    }
    return 0;
}

// Physical drive model backing a volume, via IOCTL (no WMI/COM).
static std::string volumeModel(const wchar_t* mount) {
    std::wstring vol = L"\\\\.\\";
    vol += mount;
    if (!vol.empty() && vol.back() == L'\\') vol.pop_back();
    HANDLE h = CreateFileW(vol.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    std::string model;
    VOLUME_DISK_EXTENTS ext{}; DWORD ret = 0;
    if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                        &ext, sizeof(ext), &ret, nullptr) && ext.NumberOfDiskExtents > 0) {
        DWORD diskNum = ext.Extents[0].DiskNumber;
        CloseHandle(h);
        std::wstring pd = L"\\\\.\\PhysicalDrive" + std::to_wstring(diskNum);
        HANDLE hd = CreateFileW(pd.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                nullptr, OPEN_EXISTING, 0, nullptr);
        if (hd != INVALID_HANDLE_VALUE) {
            STORAGE_PROPERTY_QUERY q{}; q.PropertyId = StorageDeviceProperty; q.QueryType = PropertyStandardQuery;
            BYTE out[1024]{}; DWORD rb = 0;
            if (DeviceIoControl(hd, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof(q), out, sizeof(out), &rb, nullptr)) {
                auto* desc = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR*>(out);
                if (desc->ProductIdOffset && desc->ProductIdOffset < rb) {
                    model = reinterpret_cast<const char*>(out) + desc->ProductIdOffset;
                    while (!model.empty() && (model.back() == ' ' || model.back() == '\0')) model.pop_back();
                    size_t b = model.find_first_not_of(' ');
                    if (b != std::string::npos) model = model.substr(b);
                }
            }
            CloseHandle(hd);
        }
        return model;
    }
    CloseHandle(h);
    return model;
}

namespace {
struct StaticHw {
    std::string cpuModel, osName;
    int cpuMhz = 0, cpuPhysical = 0, memSpeedMhz = 0;
};
const StaticHw& staticHw() {
    static StaticHw hw = [] {
        StaticHw h;
        const wchar_t* cpuKey = L"HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0";
        h.cpuModel = regString(HKEY_LOCAL_MACHINE, cpuKey, L"ProcessorNameString");
        size_t b = h.cpuModel.find_first_not_of(' ');
        if (b != std::string::npos) h.cpuModel = h.cpuModel.substr(b);
        h.cpuMhz = static_cast<int>(regDword(HKEY_LOCAL_MACHINE, cpuKey, L"~MHz"));
        h.cpuPhysical = physicalCores();
        h.memSpeedMhz = ramSpeedMhz();
        h.osName = regString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion", L"ProductName");
        if (h.osName.empty()) h.osName = "Windows";
        return h;
    }();
    return hw;
}
}  // namespace

// ─────────────────────────── POSIX (Linux / others) ───────────────────────────
#else
#include <fstream>
#include <sstream>
#include <set>
#include <unistd.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#if defined(__ANDROID__)
#include <sys/system_properties.h>
#endif

#if defined(__APPLE__)
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#endif

#if defined(__linux__)
#include <fcntl.h>
#include <time.h>
#include <cstdio>
// Read /etc/os-release into key→value (values unquoted).
static std::map<std::string, std::string> osRelease() {
    std::map<std::string, std::string> m;
    std::ifstream f("/etc/os-release"); std::string line;
    while (std::getline(f, line)) {
        auto eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string k = line.substr(0, eq), v = line.substr(eq + 1);
        if (v.size() >= 2 && v.front() == '"' && v.back() == '"') v = v.substr(1, v.size() - 2);
        m[k] = v;
    }
    return m;
}
// First matching field from /proc/cpuinfo (e.g. "model name").
static std::string cpuinfoField(const char* key) {
    std::ifstream f("/proc/cpuinfo"); std::string line;
    while (std::getline(f, line)) {
        if (line.rfind(key, 0) == 0) {
            auto c = line.find(':');
            if (c != std::string::npos) {
                std::string v = line.substr(c + 1);
                size_t b = v.find_first_not_of(" \t");
                return b == std::string::npos ? std::string() : v.substr(b);
            }
        }
    }
    return {};
}
static int linuxPhysicalCores() {
    std::ifstream f("/proc/cpuinfo"); std::string line;
    std::set<std::pair<int, int>> cores; int phys = -1, core = -1;
    while (std::getline(f, line)) {
        if (line.rfind("physical id", 0) == 0) { auto c = line.find(':'); if (c != std::string::npos) phys = atoi(line.c_str() + c + 1); }
        else if (line.rfind("core id", 0) == 0) { auto c = line.find(':'); if (c != std::string::npos) core = atoi(line.c_str() + c + 1); }
        else if (line.empty()) { if (phys >= 0 && core >= 0) cores.insert({phys, core}); phys = core = -1; }
    }
    if (phys >= 0 && core >= 0) cores.insert({phys, core});
    return static_cast<int>(cores.size());
}
static std::string readSysfsLine(const char* path) {
    std::ifstream f(path);
    std::string line;
    if (!std::getline(f, line)) return {};
    while (!line.empty() && (line.back() == '\r' || line.back() == '\n' || line.back() == ' ')) line.pop_back();
    return line;
}
#if defined(__ANDROID__)
static std::string androidProp(const char* key) {
    char v[PROP_VALUE_MAX]{};
    if (__system_property_get(key, v) > 0 && v[0]) return v;
    return {};
}
#endif
static int linuxOnlineCpuCount() {
    const int parsed = dice::sysinfo::detail::parseCpuListCount(readSysfsLine("/sys/devices/system/cpu/online"));
    if (parsed > 0) return parsed;
    const int hw = static_cast<int>(std::thread::hardware_concurrency());
    return hw > 0 ? hw : 1;
}
static int linuxMaxCpuMhz() {
    int best = 0;
    char path[96];
    for (int i = 0; i < 16; ++i) {
        for (const char* fmt : {
            "/sys/devices/system/cpu/cpufreq/policy%d/cpuinfo_max_freq",
            "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq",
        }) {
            std::snprintf(path, sizeof(path), fmt, i);
            const std::string khz = readSysfsLine(path);
            if (khz.empty()) continue;
            const int mhz = static_cast<int>(std::strtol(khz.c_str(), nullptr, 10) / 1000);
            if (mhz > best) best = mhz;
        }
    }
    return best;
}
// /proc files often report size 0; read(2) until EOF rather than trusting ifstream.
static std::string readSmallFile(const char* path) {
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return {};
    std::string out;
    char buf[512];
    ssize_t n = 0;
    while ((n = ::read(fd, buf, sizeof(buf))) > 0) {
        out.append(buf, static_cast<size_t>(n));
        if (out.size() > 8192) break;
    }
    ::close(fd);
    while (!out.empty() && (out.back() == '\0' || out.back() == '\n' || out.back() == '\r')) out.pop_back();
    return out;
}
static uint64_t linuxWallUs() {
    struct timespec ts{};
#if defined(CLOCK_BOOTTIME)
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0)
#endif
        clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000ull + static_cast<uint64_t>(ts.tv_nsec) / 1000ull;
}
static uint64_t sumCpuidleUs() {
    uint64_t total = 0;
    bool any = false;
    for (int cpu = 0; cpu < 128; ++cpu) {
        bool cpuHas = false;
        for (int state = 0; state < 12; ++state) {
            char path[96];
            std::snprintf(path, sizeof(path),
                "/sys/devices/system/cpu/cpu%d/cpuidle/state%d/time", cpu, state);
            const std::string line = readSmallFile(path);
            if (line.empty()) {
                if (state == 0) break;
                continue;
            }
            char* end = nullptr;
            const unsigned long long us = std::strtoull(line.c_str(), &end, 10);
            if (end == line.c_str()) continue;
            total += static_cast<uint64_t>(us);
            cpuHas = true;
            any = true;
        }
        if (!cpuHas && cpu > 16) break;
    }
    return any ? total : 0;
}
static void appendDtCompatibles(std::vector<std::string>& hints) {
    for (const char* path : {"/sys/firmware/devicetree/base/compatible", "/proc/device-tree/compatible"}) {
        const std::string data = readSmallFile(path);
        if (data.empty()) continue;
        size_t i = 0;
        while (i < data.size()) {
            const size_t e = data.find('\0', i);
            const size_t end = e == std::string::npos ? data.size() : e;
            if (end > i) hints.emplace_back(data.substr(i, end - i));
            if (e == std::string::npos) break;
            i = e + 1;
        }
        break;
    }
    for (const char* path : {"/sys/firmware/devicetree/base/model", "/proc/device-tree/model"}) {
        const std::string model = readSmallFile(path);
        if (!model.empty()) { hints.push_back(model); break; }
    }
}
static dice::sysinfo::detail::CpuTickSample readLinuxCpuTicks(int ncpus) {
    {
        const std::string text = readSmallFile("/proc/stat");
        std::istringstream in(text);
        const auto sample = dice::sysinfo::detail::cpuTicksFromProcStat(in);
        if (sample.ok) return sample;
    }
    const uint64_t wall = linuxWallUs();
    const uint64_t idleUs = sumCpuidleUs();
    if (idleUs > 0) {
        const auto sample = dice::sysinfo::detail::cpuTicksFromWallIdle(wall, idleUs, ncpus);
        if (sample.ok) return sample;
    }
    {
        const std::string text = readSmallFile("/proc/uptime");
        std::istringstream in(text);
        double up = 0, idle = 0;
        if (in >> up >> idle && idle >= 0) {
            const auto sample = dice::sysinfo::detail::cpuTicksFromWallIdle(
                wall, static_cast<uint64_t>(idle * 1000000.0 + 0.5), ncpus);
            if (sample.ok) return sample;
        }
    }
    return {};
}
// System busy%. Prefer /proc/stat; on Android use cpuidle or uptime idle against CLOCK_BOOTTIME.
// Keep the previous sample so HistorySampler's 5s interval is the window (120ms is too coarse
// when /proc/uptime only advances in whole centiseconds or seconds).
static double linuxCpuLoad() {
    const int ncpus = linuxOnlineCpuCount();
    static std::mutex mu;
    static dice::sysinfo::detail::CpuTickSample prev;
    const auto now = readLinuxCpuTicks(ncpus);
    double load = -1.0;
    {
        std::lock_guard<std::mutex> lock(mu);
        if (prev.ok) load = dice::sysinfo::detail::cpuLoadPercent(prev, now);
        if (now.ok) prev = now;
    }
    if (load >= 0) return load;
    std::this_thread::sleep_for(std::chrono::milliseconds(280));
    const auto later = readLinuxCpuTicks(ncpus);
    load = dice::sysinfo::detail::cpuLoadPercent(now.ok ? now : prev, later);
    {
        std::lock_guard<std::mutex> lock(mu);
        if (later.ok) prev = later;
    }
    if (load >= 0) return load;
    const std::string text = readSmallFile("/proc/loadavg");
    std::istringstream in(text);
    return dice::sysinfo::detail::cpuLoadFromLoadavg(in, ncpus);
}
#endif  // __linux__

#if defined(__APPLE__)
static std::string macSysctlString(const char* name) {
    size_t size = 0;
    if (sysctlbyname(name, nullptr, &size, nullptr, 0) != 0 || size == 0) return {};
    std::string value(size, '\0');
    if (sysctlbyname(name, value.data(), &size, nullptr, 0) != 0) return {};
    while (!value.empty() && value.back() == '\0') value.pop_back();
    return value;
}

static uint64_t macSysctlU64(const char* name) {
    uint64_t value = 0;
    size_t size = sizeof(value);
    if (sysctlbyname(name, &value, &size, nullptr, 0) != 0) return 0;
    return value;
}

static bool macCpuLoadInfo(host_cpu_load_info_data_t& out) {
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    return host_statistics(mach_host_self(), HOST_CPU_LOAD_INFO,
                           reinterpret_cast<host_info_t>(&out), &count) == KERN_SUCCESS;
}

static double macCpuLoad() {
    host_cpu_load_info_data_t before{}, after{};
    if (!macCpuLoadInfo(before)) return -1.0;
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    if (!macCpuLoadInfo(after)) return -1.0;
    uint64_t busy = 0, total = 0;
    for (int i = 0; i < CPU_STATE_MAX; ++i) {
        const uint64_t delta = static_cast<uint64_t>(after.cpu_ticks[i])
                             - static_cast<uint64_t>(before.cpu_ticks[i]);
        total += delta;
        if (i != CPU_STATE_IDLE) busy += delta;
    }
    return total ? 100.0 * static_cast<double>(busy) / static_cast<double>(total) : -1.0;
}

static void macProcessMemory(dice::sysinfo::SysInfo& s) {
    task_vm_info_data_t info{};
    mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO,
                  reinterpret_cast<task_info_t>(&info), &count) != KERN_SUCCESS) return;
    s.procMemMB = info.phys_footprint / (1024ull * 1024ull);
    s.memory.rssMB = info.resident_size / kMiB;
    s.procVirtualMB = info.virtual_size / kMiB;
    s.memory.compressedMB = info.compressed / kMiB;
}
#endif
#endif  // platform helpers

namespace dice::sysinfo {

void detail::readLinuxMemory(std::istream& meminfo, std::istream& status, SysInfo& info) {
    // Parse by line: some /proc entries have no unit, and status also has
    // non-numeric fields. A missing/denied counter must not look like zero.
    auto field = [](std::string_view line, std::string_view key) -> std::optional<uint64_t> {
        if (!line.starts_with(key)) return {};
        line.remove_prefix(key.size());
        const auto start = line.find_first_not_of(" \t");
        if (start == line.npos) return {};
        uint64_t value;
        auto [end, error] = std::from_chars(line.data() + start, line.data() + line.size(), value);
        if (error != std::errc{}) return {};
        auto rest = line.substr(static_cast<size_t>(end - line.data()));
        const auto unit = rest.find_first_not_of(" \t");
        if (unit == rest.npos || rest.substr(unit) != "kB") return {};
        return value;
    };
    std::optional<uint64_t> total, available, swapTotal, swapFree;
    std::string line;
    while (std::getline(meminfo, line)) {
        if (line.starts_with("MemTotal:")) total = field(line, "MemTotal:");
        else if (line.starts_with("MemAvailable:")) available = field(line, "MemAvailable:");
        else if (line.starts_with("SwapTotal:")) swapTotal = field(line, "SwapTotal:");
        else if (line.starts_with("SwapFree:")) swapFree = field(line, "SwapFree:");
    }
    if (total && *total && available && *available <= *total) {
        info.memTotalMB = *total / 1024;
        info.memUsedMB = (*total - *available) / 1024;
        info.memLoadPct = static_cast<int>(100.0 * (*total - *available) / *total);
    }
    if (swapTotal) info.memory.swapTotalMB = *swapTotal / 1024.0;
    if (swapTotal && swapFree && *swapFree <= *swapTotal)
        info.memory.swapUsedMB = (*swapTotal - *swapFree) / 1024.0;
    while (std::getline(status, line)) {
        if (auto rss = field(line, "VmRSS:")) {
            info.memory.rssMB = *rss / 1024.0;
            info.procMemMB = *rss / 1024;
        } else if (auto size = field(line, "VmSize:")) info.procVirtualMB = *size / 1024.0;
        else if (auto swap = field(line, "VmSwap:")) info.memory.swapMB = *swap / 1024.0;
    }
}

namespace detail {
namespace {
std::string unescapeMount(const std::string& value) {
    std::string result;
    for (size_t i = 0; i < value.size(); ++i) {
        if (value[i] == '\\' && i + 3 < value.size()
            && value[i + 1] >= '0' && value[i + 1] <= '7'
            && value[i + 2] >= '0' && value[i + 2] <= '7'
            && value[i + 3] >= '0' && value[i + 3] <= '7') {
            const int c = (value[i + 1] - '0') * 64 + (value[i + 2] - '0') * 8 + value[i + 3] - '0';
            if (c > 0 && c <= 255) { result += static_cast<char>(c); i += 3; continue; }
        }
        result += value[i];
    }
    return result;
}
}
MountInfo linuxMountForPath(std::istream& mountinfo, const std::string& absolutePath) {
    MountInfo best;
    std::string line;
    while (std::getline(mountinfo, line)) {
        std::istringstream fields(line);
        std::string id, parent, device, root, mount, options, field, fs;
        if (!(fields >> id >> parent >> device >> root >> mount >> options)) continue;
        while (fields >> field && field != "-") {}
        if (field != "-" || !(fields >> fs)) continue;
        mount = unescapeMount(mount);
        if (mount.empty() || mount.front() != '/' || absolutePath.empty() || absolutePath.front() != '/') continue;
        const bool matches = mount == "/" || absolutePath == mount
            || (absolutePath.size() > mount.size() && absolutePath.compare(0, mount.size(), mount) == 0 && absolutePath[mount.size()] == '/');
        if (matches && mount.size() >= best.mount.size()) best = {mount, fs};
    }
    return best;
}

namespace {
std::string trimCopy(std::string_view value) {
    size_t b = 0, e = value.size();
    while (b < e && std::isspace(static_cast<unsigned char>(value[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(value[e - 1]))) --e;
    return std::string(value.substr(b, e - b));
}
std::string asciiUpper(std::string_view value) {
    std::string out(value);
    for (char& c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}
bool tokenStartsAt(const std::string& u, size_t i) {
    return i == 0 || !std::isalnum(static_cast<unsigned char>(u[i - 1]));
}
std::string extractPartId(const std::string& u) {
    for (size_t i = 0; i < u.size(); ++i) {
        if (!tokenStartsAt(u, i)) continue;
        if (u.compare(i, 2, "SM") == 0 && i + 6 <= u.size()) {
            size_t n = 2;
            while (i + n < u.size() && n < 7 && std::isdigit(static_cast<unsigned char>(u[i + n]))) ++n;
            if (n >= 6) return u.substr(i, n);
        }
        if (u.compare(i, 2, "MT") == 0 && i + 6 <= u.size()) {
            size_t n = 2;
            while (i + n < u.size() && n < 6 && std::isdigit(static_cast<unsigned char>(u[i + n]))) ++n;
            if (n == 6) return u.substr(i, n);
        }
        if (u.compare(i, 3, "SDM") == 0 && i + 7 <= u.size()) {
            size_t n = 3;
            while (i + n < u.size() && n < 8 && std::isdigit(static_cast<unsigned char>(u[i + n]))) ++n;
            if (n >= 6) return u.substr(i, n);
        }
    }
    return {};
}
const char* lookupSocName(const std::string& key) {
    static const std::pair<const char*, const char*> kNames[] = {
        {"SM8975", "Snapdragon 8 Elite Extreme Gen 6"},
        {"SM8950", "Snapdragon 8 Elite Gen 6"},
        {"SM8850", "Snapdragon 8 Elite Gen 5"},
        {"SM8845", "Snapdragon 8 Gen 5"},
        {"SM8750", "Snapdragon 8 Elite"},
        {"SM8735", "Snapdragon 8s Gen 4"},
        {"SM8650", "Snapdragon 8 Gen 3"},
        {"SM8635", "Snapdragon 8s Gen 3"},
        {"SM8550", "Snapdragon 8 Gen 2"},
        {"SM8475", "Snapdragon 8+ Gen 1"},
        {"SM8450", "Snapdragon 8 Gen 1"},
        {"SM8350", "Snapdragon 888"},
        {"SM8325", "Snapdragon 888+"},
        {"SM8250", "Snapdragon 865"},
        {"SM8150", "Snapdragon 855"},
        {"SM7675", "Snapdragon 7+ Gen 3"},
        {"SM7550", "Snapdragon 7 Gen 3"},
        {"SM7475", "Snapdragon 7+ Gen 2"},
        {"SM7450", "Snapdragon 7 Gen 1"},
        {"SM7435", "Snapdragon 7s Gen 2"},
        {"SM7350", "Snapdragon 780G"},
        {"SM7325P", "Snapdragon 778G+"},
        {"SM7325", "Snapdragon 778G"},
        {"SM7250", "Snapdragon 765G"},
        {"SM7225", "Snapdragon 750G"},
        {"SM7150P", "Snapdragon 730G"},
        {"SM7150", "Snapdragon 730"},
        {"SM7125", "Snapdragon 720G"},
        {"SM6475", "Snapdragon 6 Gen 1"},
        {"SM6450", "Snapdragon 6 Gen 1"},
        {"SM6375", "Snapdragon 695"},
        {"SM6350", "Snapdragon 690"},
        {"SM6225", "Snapdragon 680"},
        {"SM6150", "Snapdragon 675"},
        {"SM6125", "Snapdragon 665"},
        {"SM6115", "Snapdragon 662"},
        {"SM4450", "Snapdragon 4 Gen 2"},
        {"SM4375", "Snapdragon 4 Gen 1"},
        {"SM4350", "Snapdragon 480"},
        {"SM4250", "Snapdragon 460"},
        {"SM7635", "Snapdragon 7s Gen 3"},
        {"SDM845", "Snapdragon 845"},
        {"PINEAPPLE", "Snapdragon 8 Gen 3"},
        {"KALAMA", "Snapdragon 8 Gen 2"},
        {"WAIPIO", "Snapdragon 8 Gen 1"},
        {"TARO", "Snapdragon 8 Gen 1"},
        {"CAPE", "Snapdragon 8+ Gen 1"},
        {"PALIMA", "Snapdragon 8+ Gen 1"},
        {"LAHAINA", "Snapdragon 888"},
        {"KONA", "Snapdragon 865"},
        {"MSMNILE", "Snapdragon 855"},
        {"HANA", "Snapdragon 855"},
        {"SUN", "Snapdragon 8 Elite"},
        {"HAMOA", "Snapdragon X Elite"},
        {"PAKALA", "Snapdragon 8 Elite"},
        {"CANOE", "Snapdragon 8 Elite Gen 5"},
        {"KAANAPALI", "Snapdragon 8 Elite Gen 5"},
        {"MOLOKAI", "Snapdragon 8 Gen 5"},
        {"TUNA", "Snapdragon 8s Gen 4"},
        {"LANAI", "Snapdragon 8 Gen 3"},
        {"KAILUA", "Snapdragon 8 Gen 2"},
        {"CROW", "Snapdragon 7+ Gen 3"},
        {"CLIFFS", "Snapdragon 7 Gen 3"},
        {"FILLMORE", "Snapdragon 7 Gen 1"},
        {"KODIAK", "Snapdragon 778G"},
        {"YUPIK", "Snapdragon 778G"},
        {"CEDROS", "Snapdragon 780G"},
        {"SAIPAN", "Snapdragon 765G"},
        {"LITO", "Snapdragon 765G"},
        {"MOOREA", "Snapdragon 730"},
        {"MAGPIE", "Snapdragon 730"},
        {"RENNELL", "Snapdragon 720G"},
        {"ATOLL", "Snapdragon 720G"},
        {"DIVAR", "Snapdragon 680"},
        {"BENGAL", "Snapdragon 680"},
        {"STRAIT", "Snapdragon 695"},
        {"BITRA", "Snapdragon 690"},
        {"TALOS", "Snapdragon 675"},
        {"NICOBAR", "Snapdragon 665"},
        {"TRINKET", "Snapdragon 665"},
        {"MANNAR", "Snapdragon 480"},
        {"CLARENCE", "Snapdragon 4 Gen 2"},
        {"HOLI", "Snapdragon 4 Gen 1"},
        {"BLAIR", "Snapdragon 4 Gen 1"},
        {"MT6991", "Dimensity 9400"},
        {"MT6989", "Dimensity 9300"},
        {"MT6985", "Dimensity 9200"},
        {"MT6983", "Dimensity 9000"},
        {"MT6899", "Dimensity 8400"},
        {"MT6897", "Dimensity 8300"},
        {"MT6896", "Dimensity 8200"},
        {"MT6895", "Dimensity 8100"},
        {"MT6886", "Dimensity 7200"},
        {"MT6877", "Dimensity 1080"},
        {"S5E9955", "Exynos 2500"},
        {"S5E9945", "Exynos 2400"},
        {"S5E9925", "Exynos 2200"},
        {"EXYNOS2400", "Exynos 2400"},
        {"EXYNOS2200", "Exynos 2200"},
        {"EXYNOS2100", "Exynos 2100"},
        {"GS101", "Google Tensor"},
        {"GS201", "Google Tensor G2"},
        {"ZUMA", "Google Tensor G3"},
        {"ZUMAPRO", "Google Tensor G4"},
        {"KIRIN9020", "Kirin 9020"},
        {"KIRIN9010", "Kirin 9010"},
        {"KIRIN9000S", "Kirin 9000s"},
        {"KIRIN9000", "Kirin 9000"},
    };
    for (const auto& row : kNames) if (key == row.first) return row.second;
    return nullptr;
}
bool looksLikeMarketingName(const std::string& u) {
    const bool brand = u.find("SNAPDRAGON") != std::string::npos || u.find("DIMENSITY") != std::string::npos
        || u.find("TENSOR") != std::string::npos || u.find("KIRIN") != std::string::npos
        || u.find("EXYNOS") != std::string::npos || u.find("HELIOS") != std::string::npos;
    if (!brand) return false;
    for (unsigned char c : u) if (std::isdigit(c)) return true;
    return false;
}
bool isBrandOnly(const std::string& u) {
    return u == "SNAPDRAGON" || u == "QUALCOMM" || u == "QUALCOMM SNAPDRAGON"
        || u == "QUALCOMM TECHNOLOGIES, INC." || u == "QUALCOMM TECHNOLOGIES INC"
        || u == "QUALCOMM TECHNOLOGIES, INC" || u == "MEDIATEK" || u == "DIMENSITY"
        || u == "EXYNOS" || u == "KIRIN" || u == "TENSOR" || u == "GOOGLE TENSOR"
        || u == "HELIOS" || u == "UNISOC" || u == "SPREADTRUM";
}
bool isGenericBoard(const std::string& u) {
    return u == "QCOM" || u == "MT" || u == "SAMSUNG" || u == "UNISOC" || u == "GENERIC"
        || u == "SPRD" || u == "HISI" || u == "DEFAULT";
}
const char* lookupSocNameOrPart(const std::string& u) {
    if (const char* name = lookupSocName(u)) return name;
    const std::string part = extractPartId(u);
    return part.empty() ? nullptr : lookupSocName(part);
}
template <typename Fn>
void forEachSocToken(const std::string& u, Fn&& fn) {
    size_t start = 0;
    for (size_t i = 0; i <= u.size(); ++i) {
        if (i < u.size() && u[i] != ',' && u[i] != ' ' && u[i] != '/' && u[i] != '_') continue;
        if (i > start) fn(u.substr(start, i - start));
        start = i + 1;
    }
}
bool isSiliconPartKey(const std::string& key) {
    const std::string part = extractPartId(key);
    if (part.size() >= 6 && lookupSocName(part)) return true;
    if (!lookupSocName(key)) return false;
    auto starts = [&](const char* p, size_t n) {
        return key.size() >= n && key.compare(0, n, p) == 0;
    };
    if (starts("SM", 2) || starts("MT", 2) || starts("SDM", 3) || starts("S5E", 3)
        || starts("EXYNOS", 6) || starts("KIRIN", 5)) return true;
    return starts("GS", 2) && key.size() >= 5 && std::isdigit(static_cast<unsigned char>(key[2]));
}
bool hasSiliconPart(const std::string& u) {
    if (isSiliconPartKey(u)) return true;
    bool found = false;
    forEachSocToken(u, [&](const std::string& tok) {
        if (!found && isSiliconPartKey(tok)) found = true;
    });
    return found;
}
bool hasSiliconMappedName(const std::vector<std::string>& candidates, std::string_view want) {
    for (const auto& candidate : candidates) {
        const std::string u = asciiUpper(trimCopy(candidate));
        if (u.empty() || !hasSiliconPart(u)) continue;
        const std::string name = prettyCpuModel(candidate);
        if (name == want) return true;
    }
    return false;
}
constexpr unsigned kCortexX1 = 0xd44;
constexpr unsigned kCortexA78 = 0xd41;
constexpr unsigned kCortexA77 = 0xd0d;
constexpr unsigned kCortexA76 = 0xd0b;
constexpr unsigned kCortexA73 = 0xd09;
constexpr unsigned kCortexA710 = 0xd47;
bool candidatesHaveSilicon(const std::vector<std::string>& candidates) {
    for (const auto& candidate : candidates) {
        if (hasSiliconPart(asciiUpper(trimCopy(candidate)))) return true;
    }
    return false;
}
bool armPartsContain(const std::vector<unsigned>& parts, unsigned part) {
    for (unsigned p : parts) if (p == part) return true;
    return false;
}
bool armPartsHaveCortexX(const std::vector<unsigned>& parts) {
    for (unsigned p : parts) {
        if (p == kCortexX1 || p == 0xd48 || p == 0xd4e || p == 0xd82 || p == 0xd85) return true;
    }
    return false;
}
}

const char* qualcommSocIdKey(int id) {
    switch (id) {
        case 321: case 341: return "SDM845";
        case 339: return "SM8150";
        case 356: return "SM8250";
        case 365: return "SM7150";
        case 366: return "SM7150P";
        case 394: return "SM6125";
        case 400: return "SM7250";
        case 417: return "SM4250";
        case 434: return "SM6350";
        case 439: return "SM8350";
        case 443: return "SM7125";
        case 444: return "SM6115";
        case 457: case 480: case 482: return "SM8450";
        case 459: return "SM7225";
        case 475: return "SM7325";
        case 499: return "SM7325P";
        case 506: case 547: return "SM7450";
        case 507: return "SM6375";
        case 519: return "SM8550";
        case 530: case 531: case 540: return "SM8475";
        case 557: return "SM8650";
        case 568: return "SM4450";
        case 618: return "SM8750";
        case 636: return "SM7635";
        case 640: case 641: return "SM6650";
        case 659: return "SM7750";
        case 660: return "SM8850";
        case 707: return "SM8975";
        case 735: return "SM8950";
        default: return nullptr;
    }
}

bool looksLikeDeviceModel(std::string_view raw) {
    const std::string s = trimCopy(raw);
    if (s.empty()) return false;
    const std::string u = asciiUpper(s);
    if (looksLikeMarketingName(u) || extractPartId(u).size() >= 6) return false;
    size_t digits = 0, letters = 0;
    for (unsigned char c : u) {
        if (std::isdigit(c)) ++digits;
        else if (std::isalpha(c)) ++letters;
        else return false;
    }
    if (digits >= 6 && letters >= 1 && letters <= 3 && std::isdigit(static_cast<unsigned char>(u.front())))
        return true;   // Xiaomi 22061218C
    if (letters >= 2 && letters <= 5 && digits >= 2 && digits <= 5 && std::isalpha(static_cast<unsigned char>(u.front())))
        return true;   // PKR110, CPH2451, RMX3830
    return false;
}

std::string prettyCpuModel(std::string_view raw) {
    const std::string trimmed = trimCopy(raw);
    if (trimmed.empty() || looksLikeDeviceModel(trimmed)) return {};
    const std::string u = asciiUpper(trimmed);
    if (isBrandOnly(u) || isGenericBoard(u)) return {};
    std::string fromPart, fromPlatform;
    auto consider = [&](const std::string& tok) {
        if (tok.empty() || isGenericBoard(tok) || isBrandOnly(tok)) return;
        const char* name = lookupSocNameOrPart(tok);
        if (!name) return;
        if (isSiliconPartKey(tok)) {
            if (fromPart.empty()) fromPart = name;
        } else if (fromPlatform.empty()) {
            fromPlatform = name;
        }
    };
    consider(u);
    forEachSocToken(u, consider);
    if (!fromPart.empty()) return fromPart;
    if (!fromPlatform.empty()) return fromPlatform;
    const std::string part = extractPartId(u);
    if (!part.empty()) {
        if (part.rfind("SM", 0) == 0 || part.rfind("SDM", 0) == 0) return "Qualcomm " + part;
        if (part.rfind("MT", 0) == 0) return "MediaTek " + part;
    }
    if (looksLikeMarketingName(u)) return trimmed;
    return {};
}

std::string pickCpuModel(const std::vector<std::string>& candidates) {
    std::string fromPart, fromPlatform, marketing, weak;
    for (const auto& candidate : candidates) {
        const std::string trimmed = trimCopy(candidate);
        if (trimmed.empty()) continue;
        const std::string u = asciiUpper(trimmed);
        const bool silicon = hasSiliconPart(u);
        bool platform = lookupSocNameOrPart(u) != nullptr;
        if (!platform) {
            forEachSocToken(u, [&](const std::string& tok) {
                if (!platform && lookupSocNameOrPart(tok)) platform = true;
            });
        }
        if (silicon || platform) {
            const std::string name = prettyCpuModel(trimmed);
            if (name.empty()) continue;
            if (silicon) {
                if (fromPart.empty()) fromPart = name;
            } else if (fromPlatform.empty()) {
                fromPlatform = name;
            }
            continue;
        }
        const std::string name = prettyCpuModel(trimmed);
        if (name.empty()) continue;
        if (looksLikeMarketingName(asciiUpper(name))) {
            if (marketing.empty()) marketing = name;
        } else if (weak.empty()) weak = name;
    }
    if (!fromPart.empty()) return fromPart;
    if (!fromPlatform.empty()) return fromPlatform;
    if (!marketing.empty()) return marketing;
    if (!weak.empty()) return weak;
    for (const auto& candidate : candidates) {
        const std::string trimmed = trimCopy(candidate);
        if (trimmed.empty() || looksLikeDeviceModel(trimmed) || isGenericBoard(asciiUpper(trimmed))
            || isBrandOnly(asciiUpper(trimmed))) continue;
        if (trimmed.find(' ') != std::string::npos && trimmed.size() > 8) return trimmed;
    }
    return {};
}

std::vector<unsigned> armCpuPartsFromCpuinfo(std::istream& in) {
    std::vector<unsigned> parts;
    std::string line;
    while (std::getline(in, line)) {
        const auto colon = line.find(':');
        if (colon == std::string::npos) continue;
        if (trimCopy(line.substr(0, colon)) != "CPU part") continue;
        const std::string value = trimCopy(line.substr(colon + 1));
        if (value.empty()) continue;
        char* end = nullptr;
        const unsigned long part = std::strtoul(value.c_str(), &end, 0);
        if (end == value.c_str() || part == 0 || part > 0xffffu) continue;
        const auto id = static_cast<unsigned>(part);
        if (!armPartsContain(parts, id)) parts.push_back(id);
    }
    return parts;
}

std::string refineQualcommPlatformName(std::string_view mapped,
                                       const std::vector<std::string>& candidates,
                                       const std::vector<unsigned>& armParts,
                                       int maxCpuMhz) {
    const std::string name(mapped);
    if (name.empty()) return name;
    const bool silicon = candidatesHaveSilicon(candidates);
    const bool hasX = armPartsHaveCortexX(armParts);
    const bool a78 = armPartsContain(armParts, kCortexA78);
    const bool a77 = armPartsContain(armParts, kCortexA77);
    const bool a76 = armPartsContain(armParts, kCortexA76);
    const bool a73 = armPartsContain(armParts, kCortexA73);
    const bool a710 = armPartsContain(armParts, kCortexA710);

    auto clock865 = [&]() -> std::string {
        if (maxCpuMhz >= 3180) return "Snapdragon 870";
        if (maxCpuMhz >= 3000) return "Snapdragon 865+";
        return "Snapdragon 865";
    };
    // SM7325 covers the 778G, 778G+ and 782G; the 780G is SM7350 and only an
    // SM7350 part or the cedros platform names it. The kgsl GPU node is no
    // evidence: some 778G kernels report "Adreno642" without the L.
    auto clock778 = [&]() -> std::string {
        if (maxCpuMhz >= 2650) return "Snapdragon 782G";
        if (maxCpuMhz >= 2480) return "Snapdragon 778G+";
        return "Snapdragon 778G";
    };

    if (name == "Snapdragon 865" || name == "Snapdragon 865+" || name == "Snapdragon 870")
        return clock865();
    if (name == "Snapdragon 855" || name == "Snapdragon 855+") {
        if (maxCpuMhz >= 2920) return "Snapdragon 855+";
        return "Snapdragon 855";
    }
    if (name == "Snapdragon 888" || name == "Snapdragon 888+") {
        if (silicon && hasSiliconMappedName(candidates, "Snapdragon 888+")) return "Snapdragon 888+";
        if (silicon && hasSiliconMappedName(candidates, "Snapdragon 888")) {
            if (maxCpuMhz >= 2950) return "Snapdragon 888+";
            return "Snapdragon 888";
        }
        if (hasX) return maxCpuMhz >= 2950 ? "Snapdragon 888+" : "Snapdragon 888";
        if (a78) return clock778();
        return name;
    }
    if (name == "Snapdragon 778G" || name == "Snapdragon 778G+" || name == "Snapdragon 782G"
        || name == "Snapdragon 780G") {
        if (silicon && hasSiliconMappedName(candidates, "Snapdragon 780G")) return "Snapdragon 780G";
        if (silicon && hasSiliconMappedName(candidates, "Snapdragon 778G+")) return "Snapdragon 778G+";
        if (name == "Snapdragon 780G") return name;
        return clock778();
    }
    if (name == "Snapdragon 8 Gen 1" || name == "Snapdragon 8+ Gen 1") {
        if (silicon && hasSiliconMappedName(candidates, "Snapdragon 7+ Gen 2")) return "Snapdragon 7+ Gen 2";
        if (silicon && hasSiliconMappedName(candidates, "Snapdragon 8+ Gen 1")) return "Snapdragon 8+ Gen 1";
        if (!silicon && a710 && !hasX) return "Snapdragon 7+ Gen 2";
        if (maxCpuMhz >= 3100) return "Snapdragon 8+ Gen 1";
        if (name == "Snapdragon 8+ Gen 1") return name;
        return "Snapdragon 8 Gen 1";
    }
    if (name == "Snapdragon 680" || name == "Snapdragon 662" || name == "Snapdragon 480") {
        if (silicon) return name;
        if (a76) return "Snapdragon 480";
        if (a73 && maxCpuMhz > 0 && maxCpuMhz < 2200) return "Snapdragon 662";
        if (a73) return "Snapdragon 680";
        return name;
    }
    if (name == "Snapdragon 765G" || name == "Snapdragon 750G" || name == "Snapdragon 768G") {
        if (silicon && hasSiliconMappedName(candidates, "Snapdragon 750G")) return "Snapdragon 750G";
        if (silicon && !a77) {
            if (maxCpuMhz >= 2700) return "Snapdragon 768G";
            return "Snapdragon 765G";
        }
        if (!silicon && a77 && !a76) return "Snapdragon 750G";
        if (a76 && maxCpuMhz >= 2700) return "Snapdragon 768G";
        return "Snapdragon 765G";
    }
    if (name == "Snapdragon 4 Gen 1" || name == "Snapdragon 695") {
        if (silicon) return name;
        if (a76) return "Snapdragon 480";
        if (a78 && maxCpuMhz >= 2180) return "Snapdragon 695";
        return name;
    }
    return name;
}

CpuTickSample cpuTicksFromProcStat(std::istream& in) {
    std::string cpu;
    uint64_t u = 0, n = 0, s = 0, i = 0, w = 0, irq = 0, sirq = 0, st = 0;
    if (!(in >> cpu) || cpu != "cpu") return {};
    if (!(in >> u >> n >> s >> i)) return {};
    in >> w >> irq >> sirq >> st;
    CpuTickSample out;
    out.idle = i + w;
    out.total = u + n + s + i + w + irq + sirq + st;
    out.ok = out.total > 0;
    return out;
}

CpuTickSample cpuTicksFromProcUptime(std::istream& in, int ncpus) {
    double up = 0, idle = 0;
    if (ncpus <= 0 || !(in >> up >> idle) || up <= 0 || idle < 0) return {};
    CpuTickSample out;
    out.total = static_cast<uint64_t>(up * 1000000.0 * ncpus + 0.5);
    out.idle = static_cast<uint64_t>(idle * 1000000.0 + 0.5);
    out.ok = out.total > 0;
    return out;
}

CpuTickSample cpuTicksFromWallIdle(uint64_t wallUs, uint64_t idleUs, int ncpus) {
    if (ncpus <= 0 || wallUs == 0) return {};
    CpuTickSample out;
    out.total = wallUs * static_cast<uint64_t>(ncpus);
    out.idle = idleUs;
    out.ok = out.total > 0;
    return out;
}

double cpuLoadFromLoadavg(std::istream& in, int ncpus) {
    double load = -1;
    if (ncpus <= 0 || !(in >> load) || load < 0) return -1.0;
    const double pct = 100.0 * load / static_cast<double>(ncpus);
    if (pct > 100.0) return 100.0;
    return pct;
}

double cpuLoadPercent(const CpuTickSample& before, const CpuTickSample& after) {
    if (!before.ok || !after.ok || after.total <= before.total) return -1.0;
    const uint64_t dt = after.total - before.total;
    const uint64_t di = after.idle >= before.idle ? after.idle - before.idle : 0;
    const uint64_t busy = dt > di ? dt - di : 0;
    const double pct = 100.0 * static_cast<double>(busy) / static_cast<double>(dt);
    if (pct < 0.0) return 0.0;
    if (pct > 100.0) return 100.0;
    return pct;
}

int parseCpuListCount(std::string_view spec) {
    int total = 0;
    size_t i = 0;
    const std::string s = trimCopy(spec);
    while (i < s.size()) {
        while (i < s.size() && (s[i] == ',' || s[i] == ' ')) ++i;
        if (i >= s.size()) break;
        if (s[i] < '0' || s[i] > '9') return 0;
        int start = 0;
        while (i < s.size() && s[i] >= '0' && s[i] <= '9') start = start * 10 + (s[i++] - '0');
        int end = start;
        if (i < s.size() && s[i] == '-') {
            ++i;
            if (i >= s.size() || s[i] < '0' || s[i] > '9') return 0;
            end = 0;
            while (i < s.size() && s[i] >= '0' && s[i] <= '9') end = end * 10 + (s[i++] - '0');
        }
        if (end < start) return 0;
        total += end - start + 1;
    }
    return total;
}
}

std::optional<DiskInfo> diskForPath(const std::filesystem::path& dataPath) {
    namespace fs = std::filesystem;
    if (dataPath.empty()) return std::nullopt;
    std::error_code ec;
    const auto resolved = fs::canonical(dataPath, ec);
    if (ec) return std::nullopt;
    const auto status = fs::status(resolved, ec);
    if (ec || (!fs::is_regular_file(status) && !fs::is_directory(status))) return std::nullopt;

    // POSIX accepts a file path and must keep it: a container can bind-mount a
    // database file from a different filesystem than its parent directory.
#if defined(_WIN32)
    const auto probe = fs::is_directory(status) ? resolved : resolved.parent_path();
#else
    const auto& probe = resolved;
#endif
    const auto space = fs::space(probe, ec);
    if (ec || space.capacity == 0 || space.capacity == static_cast<uintmax_t>(-1)
        || space.free == static_cast<uintmax_t>(-1)) return std::nullopt;
    DiskInfo disk;
    const auto utf8 = resolved.u8string();
    disk.path.assign(utf8.begin(), utf8.end());
    // Used space excludes filesystem-reserved free blocks. 'available' is the
    // writable space for the caller, not a measure of bytes already in use.
    const auto used = space.capacity > space.free ? space.capacity - space.free : 0;
    disk.totalBytes = space.capacity;
    disk.usedBytes = used;
    constexpr uint64_t gb = 1024ull * 1024ull * 1024ull;
    disk.totalGB = space.capacity / gb;
    disk.usedGB = used / gb;
    disk.loadPct = static_cast<int>(100.0L * used / space.capacity);
    // If mount metadata cannot be obtained, show the queried path, never '/'
    // or a guessed drive letter which could describe a different filesystem.
    disk.mount = disk.path;
#if defined(_WIN32)
    std::vector<wchar_t> mount(32768);
    if (GetVolumePathNameW(probe.c_str(), mount.data(), static_cast<DWORD>(mount.size()))) {
        disk.mount = narrow(mount.data());
        wchar_t label[MAX_PATH + 1]{}, filesystem[64]{};
        if (GetVolumeInformationW(mount.data(), label, MAX_PATH, nullptr, nullptr, nullptr, filesystem, 64)) {
            disk.label = narrow(label); disk.fs = narrow(filesystem);
        }
        static std::mutex modelMutex;
        static std::map<std::string, std::string> modelCache;
        std::lock_guard<std::mutex> lock(modelMutex);
        auto it = modelCache.find(disk.mount);
        if (it == modelCache.end()) it = modelCache.emplace(disk.mount, volumeModel(mount.data())).first;
        disk.model = it->second;
    }
#elif defined(__linux__)
    std::ifstream mounts("/proc/self/mountinfo");
    const auto mount = detail::linuxMountForPath(mounts, disk.path);
    if (!mount.mount.empty()) { disk.mount = mount.mount; disk.fs = mount.fs; }
#elif defined(__APPLE__)
    struct statfs volume{};
    if (statfs(resolved.c_str(), &volume) == 0) {
        disk.mount = volume.f_mntonname; disk.fs = volume.f_fstypename;
    }
#endif
    return disk;
}

SysInfo gather(const std::filesystem::path& dataPath) {
    SysInfo s;
    s.cpuCores = static_cast<int>(std::thread::hardware_concurrency());

#if defined(_WIN32)
    const StaticHw& hw = staticHw();
    s.os = hw.osName; s.osId = "windows";
    s.cpuModel = hw.cpuModel; s.cpuMhz = hw.cpuMhz; s.cpuPhysical = hw.cpuPhysical; s.memSpeedMhz = hw.memSpeedMhz;

    MEMORYSTATUSEX ms; ms.dwLength = sizeof(ms);
    if (GlobalMemoryStatusEx(&ms)) {
        s.memTotalMB = ms.ullTotalPhys / (1024ull * 1024ull);
        uint64_t availMB = ms.ullAvailPhys / (1024ull * 1024ull);
        s.memUsedMB = (s.memTotalMB > availMB) ? (s.memTotalMB - availMB) : 0;
        s.memLoadPct = static_cast<int>(ms.dwMemoryLoad);
        // The virtual counters describe the calling process's user address space.
        if (ms.ullTotalVirtual && ms.ullTotalVirtual >= ms.ullAvailVirtual)
            s.procVirtualMB = (ms.ullTotalVirtual - ms.ullAvailVirtual) / kMiB;
    }
    FILETIME idle0, kern0, user0, idle1, kern1, user1;
    if (GetSystemTimes(&idle0, &kern0, &user0)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(120));
        if (GetSystemTimes(&idle1, &kern1, &user1)) {
            uint64_t idle = ftToU64(idle1) - ftToU64(idle0);
            uint64_t kern = ftToU64(kern1) - ftToU64(kern0);
            uint64_t user = ftToU64(user1) - ftToU64(user0);
            uint64_t total = kern + user;
            if (total > 0) s.cpuLoadPct = 100.0 * static_cast<double>(total - idle) / static_cast<double>(total);
        }
    }
    PROCESS_MEMORY_COUNTERS pmc; pmc.cb = sizeof(pmc);
    if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
        s.procMemMB = pmc.WorkingSetSize / (1024ull * 1024ull);
        s.memory.rssMB = pmc.WorkingSetSize / kMiB;
    }
    // PagefileUsage on PROCESS_MEMORY_COUNTERS is commit charge, not swap.
    PageFilePages pages;
    if (EnumPageFilesW(countPageFile, &pages)) {
        SYSTEM_INFO sys{};
        GetSystemInfo(&sys);
        s.memory.swapTotalMB = pages.total * (sys.dwPageSize / kMiB);
        s.memory.swapUsedMB = pages.used * (sys.dwPageSize / kMiB);
    }


#elif defined(__linux__)
#if defined(__ANDROID__)
    s.osId = "android";
    s.os = "Android";
    {
        char release[PROP_VALUE_MAX]{};
        if (__system_property_get("ro.build.version.release", release) > 0 && release[0])
            s.os = std::string("Android ") + release;
        else {
            std::ifstream prop("/system/build.prop");
            std::string line;
            while (std::getline(prop, line)) {
                if (line.rfind("ro.build.version.release=", 0) == 0) {
                    const auto ver = line.substr(25);
                    if (!ver.empty()) s.os = "Android " + ver;
                    break;
                }
            }
        }
    }
#else
    auto osr = osRelease();
    s.os = osr.count("PRETTY_NAME") ? osr["PRETTY_NAME"] : "Linux";
    std::string id = osr.count("ID") ? osr["ID"] : "linux";
    if (id == "ubuntu" || id == "debian" || id == "centos" || id == "rocky") s.osId = id;
    else if (id == "rhel" || id == "fedora" || id == "almalinux") s.osId = "centos";
    else s.osId = "linux";
#endif
    {
        std::vector<std::string> cpuHints = {
            cpuinfoField("model name"),
            cpuinfoField("Hardware"),
            readSysfsLine("/sys/devices/soc0/machine"),
            readSysfsLine("/sys/devices/soc0/chip_name"),
        };
        appendDtCompatibles(cpuHints);
        auto appendSocId = [&](const std::string& socId) {
            if (socId.empty()) return;
            cpuHints.push_back(socId);
            bool digits = true;
            for (unsigned char c : socId) if (!std::isdigit(c)) { digits = false; break; }
            if (!digits) return;
            if (const char* key = detail::qualcommSocIdKey(std::atoi(socId.c_str()))) cpuHints.push_back(key);
            else if (socId.size() == 4) cpuHints.push_back("MT" + socId);
        };
        appendSocId(readSysfsLine("/sys/devices/soc0/soc_id"));
        appendSocId(readSysfsLine("/sys/devices/soc0/id"));
        appendSocId(readSysfsLine("/sys/devices/system/soc/soc0/id"));
#if defined(__ANDROID__)
        const auto socModel = androidProp("ro.soc.model");
        const auto socMfr = androidProp("ro.soc.manufacturer");
        cpuHints.push_back(socModel);
        cpuHints.push_back(androidProp("ro.hardware.chipname"));
        cpuHints.push_back(androidProp("ro.chipname"));
        cpuHints.push_back(androidProp("ro.board.platform"));
        cpuHints.push_back(androidProp("ro.mediatek.platform"));
        cpuHints.push_back(androidProp("ro.vendor.qti.soc_name"));
        cpuHints.push_back(androidProp("ro.vendor.soc.model"));
        appendSocId(androidProp("ro.vendor.qti.soc_id"));
        appendSocId(androidProp("ro.soc.id"));
        if (!socMfr.empty() && !socModel.empty()) cpuHints.push_back(socMfr + " " + socModel);
        if (const char* env = std::getenv("DICENEXT_SOC_MODEL")) cpuHints.emplace_back(env);
#endif
        cpuHints.push_back(readSysfsLine("/sys/devices/soc0/family"));
        std::vector<unsigned> armParts;
        {
            std::ifstream cpuinfo("/proc/cpuinfo");
            armParts = detail::armCpuPartsFromCpuinfo(cpuinfo);
        }
        s.cpuMhz = linuxMaxCpuMhz();
        if (s.cpuMhz <= 0) {
            const std::string mhz = cpuinfoField("cpu MHz");
            if (!mhz.empty()) s.cpuMhz = static_cast<int>(atof(mhz.c_str()));
        }
        s.cpuModel = detail::refineQualcommPlatformName(
            detail::pickCpuModel(cpuHints), cpuHints, armParts, s.cpuMhz);
    }
    s.cpuPhysical = linuxPhysicalCores();
    if (s.cpuPhysical <= 0) s.cpuPhysical = linuxOnlineCpuCount();
    s.cpuLoadPct = linuxCpuLoad();
    std::ifstream meminfo("/proc/meminfo"), status("/proc/self/status");
    detail::readLinuxMemory(meminfo, status, s);
    if (!s.memory.rssMB || !s.procVirtualMB) {
        std::ifstream f("/proc/self/statm");
        uint64_t sz = 0, rss = 0;
        const auto pageBytes = sysconf(_SC_PAGESIZE);
        if (pageBytes > 0 && (f >> sz >> rss)) {
            if (!s.procVirtualMB) s.procVirtualMB = sz * (pageBytes / kMiB);
            if (!s.memory.rssMB) {
                s.memory.rssMB = rss * (pageBytes / kMiB);
                s.procMemMB = static_cast<uint64_t>(*s.memory.rssMB);
            }
        }
    }

#else   // generic POSIX (macOS / BSD)
    struct utsname un; if (uname(&un) == 0) s.os = un.sysname;
#if defined(__APPLE__)
    s.osId = "macos";
    const std::string osVersion = macSysctlString("kern.osproductversion");
    s.os = osVersion.empty() ? "macOS" : "macOS " + osVersion;
    s.cpuModel = macSysctlString("machdep.cpu.brand_string");
    if (s.cpuModel.empty()) s.cpuModel = macSysctlString("hw.model");
    s.cpuPhysical = static_cast<int>(macSysctlU64("hw.physicalcpu"));
    const uint64_t logical = macSysctlU64("hw.logicalcpu");
    if (logical > 0) s.cpuCores = static_cast<int>(logical);
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t vmCount = HOST_VM_INFO64_COUNT;
    vm_size_t pageSize = 0;
    if (host_statistics64(mach_host_self(), HOST_VM_INFO64,
                          reinterpret_cast<host_info64_t>(&vm), &vmCount) == KERN_SUCCESS &&
        host_page_size(mach_host_self(), &pageSize) == KERN_SUCCESS && pageSize > 0) {
        s.memTotalMB = macSysctlU64("hw.memsize") / (1024ull * 1024ull);
        const uint64_t availablePages = static_cast<uint64_t>(vm.free_count)
                                      + static_cast<uint64_t>(vm.inactive_count)
                                      + static_cast<uint64_t>(vm.speculative_count);
        const uint64_t availableMB = availablePages * static_cast<uint64_t>(pageSize) / (1024ull * 1024ull);
        s.memUsedMB = s.memTotalMB > availableMB ? s.memTotalMB - availableMB : 0;
        if (s.memTotalMB > 0) s.memLoadPct = static_cast<int>(100ull * s.memUsedMB / s.memTotalMB);
    }
    s.cpuLoadPct = macCpuLoad();
    macProcessMemory(s);
    struct xsw_usage swap{};
    size_t swapSize = sizeof(swap);
    if (sysctlbyname("vm.swapusage", &swap, &swapSize, nullptr, 0) == 0 && swapSize == sizeof(swap)) {
        s.memory.swapTotalMB = swap.xsu_total / kMiB;
        s.memory.swapUsedMB = swap.xsu_used / kMiB;
    }
#else
    s.osId = "linux";
#endif
#endif
    if (auto disk = diskForPath(dataPath)) s.disks.push_back(std::move(*disk));
    return s;
}

}  // namespace dice::sysinfo
