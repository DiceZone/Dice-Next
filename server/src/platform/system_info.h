#pragma once
// lightweight host system-info gathering. Implemented in system_info.cpp
// so <windows.h> stays out of the big header TUs (avoids the max/min macro clash).
#include <string>
#include <string_view>
#include <vector>
#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <optional>

namespace dice::sysinfo {

/// The filesystem containing the instance's database (not folder size).
struct DiskInfo {
    std::string path;           // resolved data path used for the query
    std::string mount;          // e.g. "C:\\"
    std::string label;          // volume label (may be empty)
    std::string fs;             // filesystem, e.g. "NTFS"
    std::string model;          // physical drive model (WMI; may be empty)
    uint64_t    totalGB = 0;
    uint64_t    usedGB  = 0;
    int         loadPct = 0;
    uint64_t    totalBytes = 0, usedBytes = 0;  // preserve small volumes and sub-GiB changes
};

// Missing counters stay null: zero means a successful reading, including
// enabled but unused swap. Fractional MiB preserve small process swap values.
struct MemoryUsage {
    std::optional<double> swapTotalMB, swapUsedMB;
    std::optional<double> rssMB, swapMB, compressedMB;
};

struct HostMetrics {
    std::optional<double> diskTotalMB, diskUsedMB;
    std::optional<double> diskReadBps, diskWriteBps, netRxBps, netTxBps;
    std::optional<double> load1, load5, load15;
};

struct SysInfo {
    std::string os          = "Unknown";   // pretty display name, e.g. "Ubuntu 22.04 LTS"
    std::string osId        = "unknown";    // logo key: windows/ubuntu/debian/centos/rocky/linux/macos/android
    // CPU
    std::string cpuModel;                 // e.g. "AMD Ryzen 7 5800X"
    int      cpuCores    = 0;             // logical processors
    int      cpuPhysical = 0;             // physical cores (0 = unknown)
    int      cpuMhz      = 0;             // base frequency in MHz (0 = unknown)
    double   cpuLoadPct  = -1.0;          // -1 = unavailable
    // Memory
    uint64_t memTotalMB  = 0;
    uint64_t memUsedMB   = 0;
    int      memLoadPct  = 0;
    int      memSpeedMhz = 0;             // module speed (WMI; 0 = unknown)
    uint64_t procMemMB   = 0;             // legacy: footprint on macOS, RSS elsewhere
    std::optional<double> procVirtualMB;  // snapshot only, includes reserved address space
    MemoryUsage memory;
    HostMetrics host;
    // Zero or one filesystem: the volume containing the selected data path.
    std::vector<DiskInfo> disks;
};

/// Gather system info. On Windows samples CPU over a brief interval (~120ms).
/// Static hardware details (CPU model, physical cores, RAM speed, disk models)
/// are probed once and cached; only live load figures are re-sampled per call.
SysInfo gather(const std::filesystem::path& dataPath = ".");

/// Query only this existing file/directory's filesystem. Never fall back to an
/// unrelated root/system disk on failure; symlinks are resolved before probing.
std::optional<DiskInfo> diskForPath(const std::filesystem::path& dataPath);

namespace detail {
void readLinuxMemory(std::istream& meminfo, std::istream& status, SysInfo& info);
struct MountInfo { std::string mount, fs; };
/// Longest component-prefix match in Linux mountinfo (including bind mounts).
/// Kept platform-independent so mount escaping/container cases run on all CI OSes.
MountInfo linuxMountForPath(std::istream& mountinfo, const std::string& absolutePath);

/// Map a SoC id / board platform / cpuinfo Hardware string to a marketing CPU name.
/// Phone model codes such as PKR110 or 22061218C yield an empty string.
/// Brand-only strings such as "Snapdragon" also yield empty so a later SM#### / platform name can win.
/// SM/MT/SDM part numbers beat platform codenames. Qualcomm HLOS names (lahaina,
/// bengal, lito, holi, kodiak…) are shared by a family, not a single SKU.
std::string prettyCpuModel(std::string_view raw);
std::string pickCpuModel(const std::vector<std::string>& candidates);
/// Unique ARM `CPU part` values from `/proc/cpuinfo` (hex, e.g. 0xd41).
std::vector<unsigned> armCpuPartsFromCpuinfo(std::istream& in);
/// Disambiguate a family default using CPU parts and max clock (MHz).
/// Clock still applies when the silicon id is shared (865/870).
std::string refineQualcommPlatformName(std::string_view mapped,
                                       const std::vector<std::string>& candidates,
                                       const std::vector<unsigned>& armParts,
                                       int maxCpuMhz = 0);
/// Qualcomm socinfo numeric id (`/sys/devices/soc0/soc_id`) → SM/SDM key, or null.
const char* qualcommSocIdKey(int id);

struct CpuTickSample { uint64_t idle = 0; uint64_t total = 0; bool ok = false; };
CpuTickSample cpuTicksFromProcStat(std::istream& in);
/// `/proc/uptime` idle is seconds across all CPUs; @p ncpus scales wall time to the same unit.
CpuTickSample cpuTicksFromProcUptime(std::istream& in, int ncpus);
/// Wall-clock microseconds × online CPUs versus idle microseconds (cpuidle or uptime idle).
CpuTickSample cpuTicksFromWallIdle(uint64_t wallUs, uint64_t idleUs, int ncpus);
/// `/proc/loadavg` 1-minute load as an approximate busy percent (0–100).
double cpuLoadFromLoadavg(std::istream& in, int ncpus);
double cpuLoadPercent(const CpuTickSample& before, const CpuTickSample& after);
int parseCpuListCount(std::string_view spec);
}

}  // namespace dice::sysinfo
