#include "test_framework.h"
#include "platform/system_info.h"
#include <atomic>
#include <chrono>
#include <fstream>
#include <sstream>
#include <stdexcept>

namespace {
namespace fs = std::filesystem;
using dice::sysinfo::detail::linuxMountForPath;
using dice::sysinfo::detail::prettyCpuModel;
using dice::sysinfo::detail::pickCpuModel;
using dice::sysinfo::detail::armCpuPartsFromCpuinfo;
using dice::sysinfo::detail::refineQualcommPlatformName;
using dice::sysinfo::detail::qualcommSocIdKey;
using dice::sysinfo::detail::cpuTicksFromProcStat;
using dice::sysinfo::detail::cpuTicksFromProcUptime;
using dice::sysinfo::detail::cpuTicksFromWallIdle;
using dice::sysinfo::detail::cpuLoadFromLoadavg;
using dice::sysinfo::detail::cpuLoadPercent;
using dice::sysinfo::detail::parseCpuListCount;
std::string utf8(const fs::path& p) { const auto s = p.u8string(); return {s.begin(), s.end()}; }
struct TempData {
    fs::path root, file;
    TempData() {
        static std::atomic<unsigned> seq{0};
        const auto base = fs::temp_directory_path();
        for (int i = 0; i < 20; ++i) {
            const auto candidate = base / ("dice-next-sysinfo-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" + std::to_string(++seq));
            if (fs::create_directory(candidate)) { root = candidate; break; }
        }
        if (root.empty()) throw std::runtime_error("Cannot create isolated sysinfo fixture");
        const auto data = root / fs::path(u8"骰娘 数据");
        fs::create_directory(data);
        file = data / "dice.db";
        std::ofstream(file) << "isolated sysinfo fixture";
    }
    ~TempData() { std::error_code ec; if (!root.empty()) fs::remove_all(root, ec); }
};
const char* mounts =
    "1 0 0:1 / / rw - overlay overlay rw\n"
    "2 1 8:1 /docker/hosts /etc/hosts rw - ext4 /dev/sda1 rw\n"
    "3 1 8:1 /docker/hostname /etc/hostname rw - ext4 /dev/sda1 rw\n"
    "4 1 8:1 /docker/resolv /etc/resolv.conf rw - ext4 /dev/sda1 rw\n"
    "5 1 8:1 /instances /data rw shared:1 - ext4 /dev/sda1 rw\n"
    "6 5 8:2 / /data/archives rw - xfs /dev/sdb1 rw\n";
}

TEST(SystemInfo, LinuxDuplicateDeviceMountsDoNotSelectUnrelatedFilesystems) {
    std::istringstream input(mounts);
    auto result = linuxMountForPath(input, "/data/dice.db");
    ASSERT_EQ(result.mount, std::string("/data"));
    ASSERT_EQ(result.fs, std::string("ext4"));
    std::istringstream root(mounts);
    ASSERT_EQ(linuxMountForPath(root, "/opt/dice/data/dice.db").fs, std::string("overlay"));
}

TEST(SystemInfo, LinuxUsesLongestComponentPrefixAndSupportsFileBindMounts) {
    for (const auto& path : {"/data/archives", "/data/archives/dice.db"}) {
        std::istringstream input(mounts);
        ASSERT_EQ(linuxMountForPath(input, path).mount, std::string("/data/archives"));
    }
    std::istringstream neighbor(mounts);
    ASSERT_EQ(linuxMountForPath(neighbor, "/database/dice.db").mount, std::string("/"));
    std::istringstream file(std::string(mounts) + "7 5 8:3 /db/dice.db /data/dice.db rw - btrfs /dev/sdc1 rw\n");
    ASSERT_EQ(linuxMountForPath(file, "/data/dice.db").mount, std::string("/data/dice.db"));
}

TEST(SystemInfo, LinuxMountEscapesAndOptionalFieldsAreDecoded) {
    std::istringstream input("1 0 8:1 / /dice\\040data\\134next\\011tab rw shared:1 master:2 - ext4 /dev/sda rw\n");
    auto result = linuxMountForPath(input, "/dice data\\next\ttab/dice.db");
    ASSERT_EQ(result.mount, std::string("/dice data\\next\ttab"));
    ASSERT_EQ(result.fs, std::string("ext4"));
}

TEST(SystemInfo, MalformedOrMissingMountMetadataNeverInventsARootMatch) {
    for (const auto& value : {"", "broken line\n", "1 0 8:1 / /data rw missing_separator ext4\n", "1 0 8:1 / relative rw - ext4 /dev/sda rw\n"}) {
        std::istringstream input(value);
        ASSERT_TRUE(linuxMountForPath(input, "/data/dice.db").mount.empty());
    }
    std::istringstream input(mounts);
    ASSERT_TRUE(linuxMountForPath(input, "relative/dice.db").mount.empty());
}

TEST(SystemInfo, ExistingUnicodeDataFileAndDirectoryQueryTheirOwnVolume) {
    TempData data;
    const auto file = dice::sysinfo::diskForPath(data.file);
    const auto directory = dice::sysinfo::diskForPath(data.file.parent_path());
    ASSERT_TRUE(file.has_value()); ASSERT_TRUE(directory.has_value());
    ASSERT_EQ(file->path, utf8(fs::canonical(data.file)));
    ASSERT_EQ(file->mount, directory->mount);
    ASSERT_EQ(file->totalGB, directory->totalGB);
    ASSERT_TRUE(!file->mount.empty());
    ASSERT_TRUE(file->usedGB <= file->totalGB);
    ASSERT_TRUE(file->loadPct >= 0 && file->loadPct <= 100);
    const auto expected = fs::space(data.file.parent_path());
    ASSERT_EQ(file->totalGB, expected.capacity / (1024ull * 1024ull * 1024ull));
}

TEST(SystemInfo, InvalidDataPathsDoNotFallBackToOtherDisks) {
    TempData data;
    ASSERT_FALSE(dice::sysinfo::diskForPath({}).has_value());
    ASSERT_FALSE(dice::sysinfo::diskForPath(data.root / "missing" / "dice.db").has_value());
    ASSERT_TRUE(dice::sysinfo::gather(data.root / "missing" / "dice.db").disks.empty());
}

TEST(SystemInfo, DashboardSnapshotContainsExactlyOneDataVolume) {
    TempData data;
    const auto result = dice::sysinfo::gather(data.file);
    ASSERT_EQ(result.disks.size(), size_t(1));
    ASSERT_EQ(result.disks.front().path, utf8(fs::canonical(data.file)));
}

TEST(SystemInfo, SymlinkDataUsesTheResolvedTargetWhenSupported) {
    TempData data;
    std::error_code ec;
    const auto link = data.root / "linked-data";
    fs::create_directory_symlink(data.file.parent_path(), link, ec);
    if (ec) {
#if defined(_WIN32)
        // Windows may require Developer Mode/admin rights; tests never enable it.
        std::cout << "(symlink unavailable on this host; no permission changes) ";
        return;
#else
        ASSERT_FALSE(bool(ec));
#endif
    }
    const auto disk = dice::sysinfo::diskForPath(link / "dice.db");
    ASSERT_TRUE(disk.has_value());
    ASSERT_EQ(disk->path, utf8(fs::canonical(data.file)));
}

TEST(SystemInfo, AndroidSocIdsMapToMarketingCpuNamesAndSkipPhoneCodes) {
    ASSERT_EQ(prettyCpuModel("SM8750"), std::string("Snapdragon 8 Elite"));
    ASSERT_EQ(prettyCpuModel("Qualcomm Technologies, Inc. SM8475"), std::string("Snapdragon 8+ Gen 1"));
    ASSERT_EQ(prettyCpuModel("SM8475-AB"), std::string("Snapdragon 8+ Gen 1"));
    ASSERT_EQ(prettyCpuModel("pineapple"), std::string("Snapdragon 8 Gen 3"));
    ASSERT_EQ(prettyCpuModel("qcom,sm8750"), std::string("Snapdragon 8 Elite"));
    ASSERT_EQ(prettyCpuModel("qcom,sun"), std::string("Snapdragon 8 Elite"));
    ASSERT_EQ(prettyCpuModel("MT6989"), std::string("Dimensity 9300"));
    ASSERT_TRUE(prettyCpuModel("Snapdragon").empty());
    ASSERT_TRUE(prettyCpuModel("Qualcomm").empty());
    ASSERT_TRUE(prettyCpuModel("PKR110").empty());
    ASSERT_TRUE(prettyCpuModel("22061218C").empty());
    ASSERT_EQ(pickCpuModel({"PKR110", "qcom", "SM8750"}), std::string("Snapdragon 8 Elite"));
    ASSERT_EQ(pickCpuModel({"22061218C", "SM8475"}), std::string("Snapdragon 8+ Gen 1"));
    ASSERT_EQ(pickCpuModel({"Snapdragon", "qcom", "sun"}), std::string("Snapdragon 8 Elite"));
    ASSERT_EQ(pickCpuModel({"Snapdragon", "taro"}), std::string("Snapdragon 8 Gen 1"));
    ASSERT_EQ(pickCpuModel({"Snapdragon", "SM8475"}), std::string("Snapdragon 8+ Gen 1"));
    ASSERT_EQ(std::string(qualcommSocIdKey(618) ? qualcommSocIdKey(618) : ""), std::string("SM8750"));
    ASSERT_EQ(prettyCpuModel(qualcommSocIdKey(618) ? qualcommSocIdKey(618) : ""), std::string("Snapdragon 8 Elite"));
    ASSERT_TRUE(pickCpuModel({"PKR110", "22061218C", "qcom"}).empty());
    ASSERT_EQ(prettyCpuModel("lahaina"), std::string("Snapdragon 888"));
    ASSERT_EQ(prettyCpuModel("SM7325"), std::string("Snapdragon 778G"));
    ASSERT_EQ(prettyCpuModel("qcom,lahaina,qcom,sm7325"), std::string("Snapdragon 778G"));
    ASSERT_EQ(pickCpuModel({"lahaina"}), std::string("Snapdragon 888"));
    ASSERT_EQ(pickCpuModel({"SM8350", "holi"}), std::string("Snapdragon 888"));
    ASSERT_EQ(pickCpuModel({
        "Qualcomm Technologies, Inc. Lahaina",
        "qcom,lahaina",
        "holi",
        "SM7325",
    }), std::string("Snapdragon 778G"));
    ASSERT_EQ(pickCpuModel({
        "Qualcomm Technologies, Inc. Lahaina",
        "qcom,lahaina",
        qualcommSocIdKey(475) ? qualcommSocIdKey(475) : "",
    }), std::string("Snapdragon 778G"));
    ASSERT_EQ(std::string(qualcommSocIdKey(475) ? qualcommSocIdKey(475) : ""), std::string("SM7325"));
    ASSERT_EQ(std::string(qualcommSocIdKey(499) ? qualcommSocIdKey(499) : ""), std::string("SM7325P"));
    ASSERT_EQ(prettyCpuModel("kodiak"), std::string("Snapdragon 778G"));
    ASSERT_EQ(prettyCpuModel("fillmore"), std::string("Snapdragon 7 Gen 1"));
    ASSERT_EQ(prettyCpuModel("cedros"), std::string("Snapdragon 780G"));
    ASSERT_EQ(prettyCpuModel("divar"), std::string("Snapdragon 680"));
    ASSERT_EQ(prettyCpuModel("mannar"), std::string("Snapdragon 480"));
    ASSERT_EQ(prettyCpuModel("strait"), std::string("Snapdragon 695"));
    const char* cpuinfo778 =
        "processor\t: 0\nCPU implementer\t: 0x41\nCPU part\t: 0xd41\n\n"
        "processor\t: 4\nCPU implementer\t: 0x41\nCPU part\t: 0xd05\n";
    const char* cpuinfo888 =
        "processor\t: 0\nCPU implementer\t: 0x41\nCPU part\t: 0xd44\n\n"
        "processor\t: 1\nCPU implementer\t: 0x41\nCPU part\t: 0xd41\n";
    const char* cpuinfoA73 =
        "processor\t: 0\nCPU part\t: 0xd09\n\nprocessor\t: 4\nCPU part\t: 0xd03\n";
    const char* cpuinfoA76 =
        "processor\t: 0\nCPU part\t: 0xd0b\n\nprocessor\t: 2\nCPU part\t: 0xd05\n";
    const char* cpuinfoA77 =
        "processor\t: 0\nCPU part\t: 0xd0d\n\nprocessor\t: 2\nCPU part\t: 0xd05\n";
    const char* cpuinfoA710 =
        "processor\t: 0\nCPU part\t: 0xd47\n\nprocessor\t: 4\nCPU part\t: 0xd46\n";
    auto partsOf = [](const char* text) {
        std::istringstream in(text);
        return armCpuPartsFromCpuinfo(in);
    };
    const auto arm778 = partsOf(cpuinfo778);
    const auto arm888 = partsOf(cpuinfo888);
    const auto armA73 = partsOf(cpuinfoA73);
    const auto armA76 = partsOf(cpuinfoA76);
    const auto armA77 = partsOf(cpuinfoA77);
    const auto armA710 = partsOf(cpuinfoA710);
    const std::vector<std::string> lahainaOnly{"Qualcomm Technologies, Inc. Lahaina", "qcom,lahaina", "lahaina"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(lahainaOnly), lahainaOnly, arm778),
              std::string("Snapdragon 778G"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(lahainaOnly), lahainaOnly, arm888),
              std::string("Snapdragon 888"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(lahainaOnly), lahainaOnly, arm778, 2700),
              std::string("Snapdragon 782G"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(lahainaOnly), lahainaOnly, arm778, 2400),
              std::string("Snapdragon 778G"));
    const std::vector<std::string> sm7325{"Qualcomm Technologies, Inc. Lahaina", "qcom,lahaina", "lahaina", "SM7325"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(sm7325), sm7325, arm778, 2400),
              std::string("Snapdragon 778G"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(sm7325), sm7325, arm778, 2500),
              std::string("Snapdragon 778G+"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(sm7325), sm7325, arm778, 2700),
              std::string("Snapdragon 782G"));
    // No part number: a 778G-family codename or marketing name stays 778G-family.
    for (const std::vector<std::string>& hints : {
             std::vector<std::string>{"Qualcomm Technologies, Inc YUPIK", "qcom,lahaina", "lahaina"},
             std::vector<std::string>{"kodiak"},
             std::vector<std::string>{"Snapdragon 778G"},
         }) {
        ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(hints), hints, arm778, 2400),
                  std::string("Snapdragon 778G"));
        ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(hints), hints, arm778, 2500),
                  std::string("Snapdragon 778G+"));
    }
    const std::vector<std::string> sm7350{"lahaina", "SM7350"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(sm7350), sm7350, arm778, 2400),
              std::string("Snapdragon 780G"));
    const std::vector<std::string> cedros{"cedros"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(cedros), cedros, arm778, 2400),
              std::string("Snapdragon 780G"));
    const std::vector<std::string> real888{"lahaina", "SM8350"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(real888), real888, arm778),
              std::string("Snapdragon 888"));
    const std::vector<std::string> kona{"kona"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(kona), kona, {}, 2840), std::string("Snapdragon 865"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(kona), kona, {}, 3100), std::string("Snapdragon 865+"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(kona), kona, {}, 3200), std::string("Snapdragon 870"));
    const std::vector<std::string> sm8250{"SM8250"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(sm8250), sm8250, {}, 3200),
              std::string("Snapdragon 870"));
    const std::vector<std::string> bengal{"bengal"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(bengal), bengal, armA73, 2400),
              std::string("Snapdragon 680"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(bengal), bengal, armA73, 2000),
              std::string("Snapdragon 662"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(bengal), bengal, armA76),
              std::string("Snapdragon 480"));
    const std::vector<std::string> sm6115{"bengal", "SM6115"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(sm6115), sm6115, armA73, 2400),
              std::string("Snapdragon 662"));
    const std::vector<std::string> lito{"lito"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(lito), lito, armA76),
              std::string("Snapdragon 765G"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(lito), lito, armA76, 2800),
              std::string("Snapdragon 768G"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(lito), lito, armA77),
              std::string("Snapdragon 750G"));
    const std::vector<std::string> holi{"holi"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(holi), holi, armA76),
              std::string("Snapdragon 480"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(holi), holi, arm778, 2000),
              std::string("Snapdragon 4 Gen 1"));
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(holi), holi, arm778, 2200),
              std::string("Snapdragon 695"));
    const std::vector<std::string> palima{"palima"};
    ASSERT_EQ(refineQualcommPlatformName(pickCpuModel(palima), palima, armA710),
              std::string("Snapdragon 7+ Gen 2"));
}

TEST(SystemInfo, ProcStatAndUptimeSamplesYieldBusyPercent) {
    ASSERT_EQ(parseCpuListCount("0-7"), 8);
    ASSERT_EQ(parseCpuListCount("0-3,5,7-9"), 8);
    std::istringstream stat("cpu  100 0 50 850 0 0 0 0\ncpu0 10 0 5 85 0 0 0 0\n");
    const auto first = cpuTicksFromProcStat(stat);
    ASSERT_TRUE(first.ok);
    ASSERT_EQ(first.total, uint64_t(1000));
    ASSERT_EQ(first.idle, uint64_t(850));
    std::istringstream empty("permission denied\n");
    ASSERT_FALSE(cpuTicksFromProcStat(empty).ok);
    std::istringstream zeros("cpu  0 0 0 0 0 0 0 0\n");
    ASSERT_FALSE(cpuTicksFromProcStat(zeros).ok);
    std::istringstream uptime("100.0 400.0\n");
    const auto ticks = cpuTicksFromProcUptime(uptime, 8);
    ASSERT_TRUE(ticks.ok);
    ASSERT_EQ(ticks.total, uint64_t(800000000));
    ASSERT_EQ(ticks.idle, uint64_t(400000000));
    dice::sysinfo::detail::CpuTickSample before{400, 500, true}, after{450, 600, true};
    ASSERT_EQ(cpuLoadPercent(before, after), 50.0);
    ASSERT_EQ(cpuLoadPercent(before, before), -1.0);
    const auto wall = cpuTicksFromWallIdle(1'000'000, 4'000'000, 8);
    ASSERT_TRUE(wall.ok);
    ASSERT_EQ(wall.total, uint64_t(8'000'000));
    ASSERT_EQ(wall.idle, uint64_t(4'000'000));
    ASSERT_FALSE(cpuTicksFromWallIdle(0, 1, 8).ok);
    std::istringstream loadavg("2.0 1.0 0.5 1/200 1\n");
    ASSERT_EQ(cpuLoadFromLoadavg(loadavg, 8), 25.0);
    std::istringstream denied("permission denied\n");
    ASSERT_EQ(cpuLoadFromLoadavg(denied, 8), -1.0);
}

#include "service/sysinfo_json.h"

TEST(SystemInfoHistory, IoRatesUseActualTimeAndRecoverFromGapsAndDeviceChanges) {
    using namespace dice::sysinfo::detail;
    using namespace std::chrono_literals;
    RateSampler sampler;
    const RateSampler::Clock::time_point t{};
    ASSERT_FALSE(sampler.update({{"a", {100, 50}}}, t).input.has_value());
    auto rate = sampler.update({{"a", {155, 50}}}, t + 5500ms);
    ASSERT_EQ(rate.input.value_or(-1), 10.0);
    ASSERT_EQ(rate.output.value_or(-1), 0.0);
    ASSERT_FALSE(sampler.update({{"a", {2, 0}}}, t + 10s).input.has_value());
    ASSERT_FALSE(sampler.update({{"b", {500, 1000}}}, t + 15s).input.has_value());
    ASSERT_FALSE(sampler.update({{"b", {520, 1050}}}, t + 60s).output.has_value());
    ASSERT_EQ(sampler.update({{"b", {520, 1250}}}, t + 65s).output.value_or(-1), 40.0);
    ASSERT_FALSE(sampler.update({}, t + 70s).input.has_value());
    ASSERT_FALSE(sampler.update({{"b", {520, 1450}}}, t + 75s).output.has_value());
}

TEST(SystemInfoHistory, LinuxCountersKeepUnitsAndSkipLoopback) {
    using namespace dice::sysinfo;
    std::istringstream disk("1 2 3 4 5 6 7 8 9 10 11");
    const auto stats = detail::readBlockStats(disk);
    ASSERT_TRUE(stats.has_value());
    ASSERT_EQ(stats->input, uint64_t(1536));
    ASSERT_EQ(stats->output, uint64_t(3584));
    std::istringstream bad("1 2 3");
    ASSERT_FALSE(detail::readBlockStats(bad).has_value());
    std::istringstream network("Inter-| Receive | Transmit\n lo: 1 2 3 4 5 6 7 8 9\n"
        " eth0: 4294967297 0 0 0 0 0 0 0 12 0 0\n  veth3: 1 2 3 4 5 6 7 8 9\n failed: 1\n");
    detail::Counters counters;
    detail::readNetworkDevices(network, counters);
    ASSERT_EQ(counters.size(), size_t(1));
    ASSERT_EQ(counters.at("eth0").input, uint64_t(4294967297ULL));
    ASSERT_EQ(counters.at("eth0").output, uint64_t(12));
    HostMetrics metrics;
    std::istringstream unavailable("1.0");
    detail::readLoadAverages(unavailable, metrics);
    ASSERT_FALSE(metrics.load1.has_value());
    std::istringstream load("0.12 2.75 1.50 3/125 215\n");
    detail::readLoadAverages(load, metrics);
    ASSERT_EQ(metrics.load5.value_or(-1), 2.75);
    metrics.netTxBps = 0;
    const auto row = resourceJson({}, metrics);
    ASSERT_EQ(row.at("net_tx_bps").get<double>(), 0.0);
    ASSERT_TRUE(row.at("disk_read_bps").is_null());
    ASSERT_EQ(row.at("load_15").get<double>(), 1.5);
}

TEST(SystemInfoHistory, ProcMemoryDistinguishesMissingCountersAndUnusedSwap) {
    std::istringstream host("MemTotal: 8192 kB\nMemAvailable: 3072 kB\nHugePages_Total: 0\n"
                            "SwapTotal: 4096 kB\nSwapFree: 2560 kB\n");
    std::istringstream process("Name:\tdice-next\nVmSize:\t16896 kB\nVmRSS:\t2304 kB\nVmSwap: 0 kB\n");
    dice::sysinfo::SysInfo s;
    dice::sysinfo::detail::readLinuxMemory(host, process, s);
    ASSERT_EQ(s.memUsedMB, uint64_t(5));
    ASSERT_EQ(s.memory.swapUsedMB.value_or(-1), 1.5);
    ASSERT_EQ(s.memory.rssMB.value_or(-1), 2.25);
    ASSERT_EQ(s.procVirtualMB.value_or(-1), 16.5);
    ASSERT_EQ(s.memory.swapMB.value_or(-1), 0.0);
    std::istringstream invalid("SwapTotal: 512 kB\nSwapFree: 1024 kB\n");
    std::istringstream denied("VmSize: -1 kB\nVmRSS: -1 kB\nVmSwap: unavailable\n");
    dice::sysinfo::SysInfo missing;
    dice::sysinfo::detail::readLinuxMemory(invalid, denied, missing);
    ASSERT_FALSE(missing.memory.swapUsedMB.has_value());
    ASSERT_FALSE(missing.memory.rssMB.has_value());
    ASSERT_FALSE(missing.procVirtualMB.has_value());
    ASSERT_FALSE(missing.memory.swapMB.has_value());
}

TEST(SystemInfoHistory, DetailedReadsPreserveLegacySamplesAndRecoverAfterClockReset) {
    using namespace dice::sysinfo;
    SampleRing ring(3);
    ring.push({10, 20, 30, 512, {4096, 0, 12.25, std::nullopt, 2.5}});
    ring.push({15, -1, 31, 530, {4096, 10, 13, 0, std::nullopt}});
    int64_t first = 0;
    auto rows = ring.since(10, &first);
    const auto compact = historyJson(rows, first, false);
    ASSERT_FALSE(compact.contains("resources"));
    ASSERT_EQ(compact.at("samples").at(0).size(), size_t(3));
    const auto detail = historyJson(rows, first, true);
    ASSERT_EQ(detail.at("first_ts").get<int>(), 10);
    const auto& last = detail.at("resources").at(0);
    ASSERT_TRUE(last.at("cpu_load").is_null());
    ASSERT_TRUE(last.at("proc_compressed_mb").is_null());
    ASSERT_EQ(last.at("proc_swap_mb").get<int>(), 0);
    const auto previous = historyJson(ring.since(0), first, true).at("resources").at(0);
    ASSERT_EQ(previous.at("proc_rss_mb").get<double>(), 12.25);
    ASSERT_TRUE(previous.at("proc_swap_mb").is_null());
    ASSERT_EQ(previous.at("proc_compressed_mb").get<double>(), 2.5);
    ring.push({5, 50, 30, {}, {}});
    ASSERT_EQ(ring.since(15, &first).size(), size_t(1));
    ASSERT_EQ(first, int64_t(5));
    ring.push({3605, 20, 30, {}, {}}); // Same server after one hour asleep.
    ASSERT_EQ(ring.since(5, &first).size(), size_t(1));
    ASSERT_EQ(first, int64_t(3605));
}

TEST(SystemInfoHistory, RingKeepsTheNewestSamplesAndAnswersIncrementalReads) {
    dice::sysinfo::SampleRing ring(3);
    for (int64_t t = 1; t <= 5; ++t) ring.push({t, double(t * 10), int(t), {}, {}});
    ASSERT_EQ(ring.size(), size_t(3));
    const auto all = ring.since(0);
    ASSERT_EQ(all.size(), size_t(3));
    ASSERT_EQ(all.front().t, int64_t(3));
    ASSERT_EQ(ring.since(4).size(), size_t(1));
    ASSERT_TRUE(ring.since(5).empty());
    ring.push({2, 1, 1, {}, {}});             // clock stepped back: start a fresh history
    ASSERT_EQ(ring.since(0).size(), size_t(1));
}

TEST(SystemInfoHistory, SamplerCollectsInTheBackgroundAndServesCachedSnapshots) {
    auto& sampler = dice::sysinfo::HistorySampler::instance();
    sampler.start(std::filesystem::temp_directory_path());
    const auto info = sampler.latest();
    ASSERT_TRUE(info.memTotalMB > 0);
    for (int i = 0; i < 50 && sampler.since(0).empty(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const auto samples = sampler.since(0);
    ASSERT_FALSE(samples.empty());
    ASSERT_TRUE(samples.back().mem >= 0 && samples.back().mem <= 100);
    ASSERT_TRUE(sampler.since(samples.back().t).empty());
}
