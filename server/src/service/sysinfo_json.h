#pragma once
#include "sysinfo_history.h"
#include <nlohmann/json.hpp>

namespace dice::sysinfo {

inline nlohmann::json resourceJson(const MemoryUsage& memory, const HostMetrics& host) {
    const auto number = [](const std::optional<double>& mb) {
        return mb ? nlohmann::json(*mb) : nlohmann::json(nullptr);
    };
    return {{"swap_total_mb", number(memory.swapTotalMB)}, {"swap_used_mb", number(memory.swapUsedMB)},
            {"proc_rss_mb", number(memory.rssMB)}, {"proc_swap_mb", number(memory.swapMB)},
            {"proc_compressed_mb", number(memory.compressedMB)},
            {"disk_total_mb", number(host.diskTotalMB)}, {"disk_used_mb", number(host.diskUsedMB)},
            {"disk_read_bps", number(host.diskReadBps)}, {"disk_write_bps", number(host.diskWriteBps)},
            {"net_rx_bps", number(host.netRxBps)}, {"net_tx_bps", number(host.netTxBps)},
            {"load_1", number(host.load1)}, {"load_5", number(host.load5)}, {"load_15", number(host.load15)}};
}

inline nlohmann::json historyJson(const std::vector<Sample>& samples, int64_t first, bool performance) {
    using J = nlohmann::json;
    J legacy = J::array(), resources = J::array();
    for (const auto& s : samples) {
        legacy.push_back(J::array({s.t, s.cpu, s.mem}));
        if (performance) {
            auto row = resourceJson(s.memory, s.host);
            row["t"] = s.t;
            row["cpu_load"] = s.cpu >= 0 ? J(s.cpu) : J(nullptr);
            row["mem_used_mb"] = s.usedMB ? J(*s.usedMB) : J(nullptr);
            resources.push_back(std::move(row));
        }
    }
    J out{{"interval", HistorySampler::kIntervalSeconds},
          {"window", SampleRing::kWindowSeconds},
          {"samples", std::move(legacy)}};
    if (performance) {
        out["first_ts"] = first;
        out["resources"] = std::move(resources);
    }
    return out;
}
} // namespace dice::sysinfo
