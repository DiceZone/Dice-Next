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

#include "service/sysinfo_history.h"

TEST(SystemInfoHistory, RingKeepsTheNewestSamplesAndAnswersIncrementalReads) {
    dice::sysinfo::SampleRing ring(3);
    for (int64_t t = 1; t <= 5; ++t) ring.push({t, double(t * 10), int(t)});
    ASSERT_EQ(ring.size(), size_t(3));
    const auto all = ring.since(0);
    ASSERT_EQ(all.size(), size_t(3));
    ASSERT_EQ(all.front().t, int64_t(3));
    ASSERT_EQ(ring.since(4).size(), size_t(1));
    ASSERT_TRUE(ring.since(5).empty());
    ring.push({2, 1, 1});                     // clock stepped back: start a fresh history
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
