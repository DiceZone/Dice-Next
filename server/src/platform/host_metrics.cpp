#include "host_metrics.h"
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <locale>
#include <sstream>
#include <utility>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <pdh.h>
#include <pdhmsg.h>
#elif defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/storage/IOBlockStorageDriver.h>
#include <cstdlib>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <net/if.h>
#include <net/route.h>
#endif

namespace dice::sysinfo {
namespace detail {
Rates RateSampler::update(Counters counters, Clock::time_point now) {
    const double elapsed = std::chrono::duration<double>(now - time_).count();
    time_ = now;
    counters.swap(previous_);
    // First sample, suspended machine or missed polls: wait for a fresh pair.
    if (elapsed < 1 || elapsed > 12 || previous_.empty() || counters.size() != previous_.size()) return {};
    double input = 0, output = 0;
    for (const auto& [name, current] : previous_) {
        const auto it = counters.find(name);
        if (it == counters.end() || current.input < it->second.input || current.output < it->second.output)
            return {};
        input += static_cast<double>(current.input - it->second.input);
        output += static_cast<double>(current.output - it->second.output);
    }
    return {input / elapsed, output / elapsed};
}

void readNetworkDevices(std::istream& input, Counters& devices) {
    std::string line;
    while (std::getline(input, line)) {
        const auto split = line.rfind(':');
        const auto start = line.find_first_not_of(" \t");
        if (split == line.npos || start >= split) continue;
        auto name = line.substr(start, split - start);
        if (name == "lo" || name.starts_with("veth")) continue;
        std::istringstream fields(line.substr(split + 1));
        IoBytes bytes{};
        uint64_t ignored;
        fields >> bytes.input;
        for (int i = 0; i < 7; ++i) fields >> ignored;
        if (fields >> bytes.output) devices.emplace(std::move(name), bytes);
    }
}

std::optional<IoBytes> readBlockStats(std::istream& input) {
    // Linux sysfs stat fields 3 and 7 are counts of 512-byte sectors even on 4K disks.
    uint64_t ignored, read, written;
    if (!(input >> ignored >> ignored >> read >> ignored >> ignored >> ignored >> written)) return {};
    constexpr auto limit = std::numeric_limits<uint64_t>::max() / 512;
    if (read > limit || written > limit) return {};
    return IoBytes{read * 512, written * 512};
}

void readLoadAverages(std::istream& input, HostMetrics& metrics) {
    double one, five, fifteen;
    input.imbue(std::locale::classic());
    if (input >> one >> five >> fifteen && one >= 0 && five >= 0 && fifteen >= 0 &&
        std::isfinite(one) && std::isfinite(five) && std::isfinite(fifteen)) {
        metrics.load1 = one;
        metrics.load5 = five;
        metrics.load15 = fifteen;
    }
}
} // namespace detail

namespace {
using detail::Counters;
using detail::IoBytes;

#if defined(__linux__)
void readDisk(Counters& disks) {
    namespace fs = std::filesystem;
    // /sys/block has whole devices. Requiring the backing device excludes loop,
    // zram and stacked device-mapper/RAID volumes that would double-count I/O.
    std::error_code ec;
    for (fs::directory_iterator it("/sys/block", ec), end; !ec && it != end; it.increment(ec)) {
        const auto& path = it->path();
        std::error_code deviceError;
        if (!fs::exists(path / "device", deviceError)) continue;
        std::ifstream in(path / "stat");
        if (auto bytes = detail::readBlockStats(in)) disks.emplace(path.filename().string(), *bytes);
    }
    if (ec) disks.clear();
}

void readNetwork(Counters& devices) {
    std::ifstream input("/proc/net/dev");
    detail::readNetworkDevices(input, devices);
}
#elif defined(__APPLE__)
std::optional<uint64_t> byteCount(CFDictionaryRef stats, CFStringRef key) {
    const auto value = static_cast<CFNumberRef>(CFDictionaryGetValue(stats, key));
    int64_t bytes = 0;
    if (value && CFGetTypeID(value) == CFNumberGetTypeID() &&
        CFNumberGetValue(value, kCFNumberSInt64Type, &bytes) && bytes >= 0) return static_cast<uint64_t>(bytes);
    return {};
}

void readDisk(Counters& disks) {
    io_iterator_t services = IO_OBJECT_NULL;
    if (IOServiceGetMatchingServices(MACH_PORT_NULL, IOServiceMatching(kIOBlockStorageDriverClass),
                                     &services) != KERN_SUCCESS) return;
    while (auto service = IOIteratorNext(services)) {
        uint64_t id = 0;
        const auto stats = IORegistryEntryCreateCFProperty(service,
            CFSTR(kIOBlockStorageDriverStatisticsKey), kCFAllocatorDefault, 0);
        if (stats && CFGetTypeID(stats) == CFDictionaryGetTypeID() &&
            IORegistryEntryGetRegistryEntryID(service, &id) == KERN_SUCCESS) {
            const auto dict = static_cast<CFDictionaryRef>(stats);
            const auto read = byteCount(dict, CFSTR(kIOBlockStorageDriverStatisticsBytesReadKey));
            const auto written = byteCount(dict, CFSTR(kIOBlockStorageDriverStatisticsBytesWrittenKey));
            if (read && written) disks.emplace(std::to_string(id), IoBytes{*read, *written});
        }
        if (stats) CFRelease(stats);
        IOObjectRelease(service);
    }
    IOObjectRelease(services);
}

void readNetwork(Counters& devices) {
    // NET_RT_IFLIST2 exposes 64-bit counters, unlike getifaddrs on Darwin.
    int mib[] = {CTL_NET, PF_ROUTE, 0, 0, NET_RT_IFLIST2, 0};
    size_t size = 0;
    if (sysctl(mib, 6, nullptr, &size, nullptr, 0) != 0 || !size) return;
    std::vector<unsigned char> buffer(size);
    if (sysctl(mib, 6, buffer.data(), &size, nullptr, 0) != 0) return;
    for (size_t pos = 0; pos + 4 <= size;) {
        uint16_t length;
        std::memcpy(&length, buffer.data() + pos, sizeof(length));
        if (length < 4 || length > size - pos) { devices.clear(); return; }
        if (buffer[pos + 3] == RTM_IFINFO2 && length >= sizeof(if_msghdr2)) {
            if_msghdr2 message{};
            std::memcpy(&message, buffer.data() + pos, sizeof(message));
            if ((message.ifm_flags & (IFF_UP | IFF_LOOPBACK)) == IFF_UP)
                devices.emplace(std::to_string(message.ifm_index),
                    IoBytes{message.ifm_data.ifi_ibytes, message.ifm_data.ifi_obytes});
        }
        pos += length;
    }
}
#elif defined(_WIN32)
void readDisk(Counters& disks) {
    PDH_HQUERY query{};
    if (PdhOpenQueryW(nullptr, 0, &query) != ERROR_SUCCESS) return;
    PDH_HCOUNTER read{}, write{};
    const auto valid = [](const PDH_RAW_COUNTER& c) {
        return (c.CStatus == PDH_CSTATUS_VALID_DATA || c.CStatus == PDH_CSTATUS_NEW_DATA) && c.FirstValue >= 0;
    };
    PDH_RAW_COUNTER rx{}, tx{};
    if (PdhAddEnglishCounterW(query, LR"(\PhysicalDisk(_Total)\Disk Read Bytes/sec)", 0, &read) == ERROR_SUCCESS &&
        PdhAddEnglishCounterW(query, LR"(\PhysicalDisk(_Total)\Disk Write Bytes/sec)", 0, &write) == ERROR_SUCCESS &&
        PdhCollectQueryData(query) == ERROR_SUCCESS &&
        PdhGetRawCounterValue(read, nullptr, &rx) == ERROR_SUCCESS && valid(rx) &&
        PdhGetRawCounterValue(write, nullptr, &tx) == ERROR_SUCCESS && valid(tx))
        disks.emplace("total", IoBytes{static_cast<uint64_t>(rx.FirstValue), static_cast<uint64_t>(tx.FirstValue)});
    PdhCloseQuery(query);
}

void readNetwork(Counters& devices) {
    PMIB_IF_TABLE2 table = nullptr;
    if (GetIfTable2(&table) != NO_ERROR) return;
    for (ULONG i = 0; i < table->NumEntries; ++i) {
        const auto& row = table->Table[i];
        if (row.Type == IF_TYPE_SOFTWARE_LOOPBACK || row.OperStatus != IfOperStatusUp ||
            row.InterfaceAndOperStatusFlags.FilterInterface) continue;
        devices.emplace(std::to_string(row.InterfaceLuid.Value), IoBytes{row.InOctets, row.OutOctets});
    }
    FreeMibTable(table);
}
#endif
} // namespace

HostMetrics HostSampler::sample(const std::vector<DiskInfo>& disks) {
    HostMetrics metrics;
    if (!disks.empty() && disks.front().totalBytes > 0) {
        metrics.diskTotalMB = disks.front().totalBytes / 1048576.0;
        metrics.diskUsedMB = disks.front().usedBytes / 1048576.0;
    }
#if defined(__linux__)
    std::ifstream load("/proc/loadavg");
    detail::readLoadAverages(load, metrics);
#elif defined(__APPLE__)
    double load[3];
    if (getloadavg(load, 3) == 3) {
        metrics.load1 = load[0];
        metrics.load5 = load[1];
        metrics.load15 = load[2];
    }
#endif
#if defined(__linux__) || defined(__APPLE__) || defined(_WIN32)
    Counters disksNow, networkNow;
    readDisk(disksNow);
    const auto disk = disk_.update(std::move(disksNow), detail::RateSampler::Clock::now());
    readNetwork(networkNow);
    const auto net = network_.update(std::move(networkNow), detail::RateSampler::Clock::now());
    metrics.diskReadBps = disk.input;
    metrics.diskWriteBps = disk.output;
    metrics.netRxBps = net.input;
    metrics.netTxBps = net.output;
#endif
    return metrics;
}
} // namespace dice::sysinfo
