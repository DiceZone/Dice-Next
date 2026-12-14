#pragma once
#include "system_info.h"
#include <chrono>
#include <map>

namespace dice::sysinfo {
namespace detail {
struct IoBytes { uint64_t input, output; };
using Counters = std::map<std::string, IoBytes>;
struct Rates { std::optional<double> input, output; };

// Keep a baseline per device so a new interface cannot contribute its entire lifetime traffic.
class RateSampler {
public:
    using Clock = std::chrono::steady_clock;
    Rates update(Counters counters, Clock::time_point now);
private:
    Clock::time_point time_{};
    Counters previous_;
};

void readNetworkDevices(std::istream& input, Counters& devices);
std::optional<IoBytes> readBlockStats(std::istream& input);
void readLoadAverages(std::istream& input, HostMetrics& metrics);
} // namespace detail

class HostSampler {
public:
    HostMetrics sample(const std::vector<DiskInfo>& disks);
private:
    detail::RateSampler disk_, network_;
};
} // namespace dice::sysinfo
