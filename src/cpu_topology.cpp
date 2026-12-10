#if defined(__linux__) && !defined(_GNU_SOURCE)
    #define _GNU_SOURCE
#endif

#include "cpu_topology.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #include <windows.h>
#elif defined(__linux__)
    #include <sched.h>
#elif defined(__APPLE__)
    #include <sys/sysctl.h>
    #include <sys/types.h>
#endif

namespace pizi
{
namespace
{
#if defined(__linux__)
constexpr int MAX_CPU_ID = 4095;

std::string
cpu_path(int cpu)
{
    return "/sys/devices/system/cpu/cpu" + std::to_string(cpu);
}

bool
read_line(const std::string& path, std::string& value)
{
    std::FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr) {
        return false;
    }
    char buffer[1024];
    const char* line = std::fgets(buffer, sizeof(buffer), file);
    std::fclose(file);
    if (line == nullptr) {
        return false;
    }
    value.assign(line);
    while (!value.empty()
           && (value.back() == '\n' || value.back() == '\r'
               || value.back() == ' ' || value.back() == '\t')) {
        value.pop_back();
    }
    return true;
}

bool
read_int(const std::string& path, long long& value)
{
    std::FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr) {
        return false;
    }
    long long parsed = 0;
    const int fields = std::fscanf(file, "%lld", &parsed);
    std::fclose(file);
    if ((fields != 1) || (parsed < 0)) {
        return false;
    }
    value = parsed;
    return true;
}

// Parse a sysfs cache size such as "32768K" or "2M" into bytes.
std::uint64_t
parse_size_value(const std::string& text)
{
    const char* p = text.c_str();
    while (*p == ' ' || *p == '\t') {
        ++p;
    }
    char* end = nullptr;
    unsigned long long value = std::strtoull(p, &end, 10);
    if ((end == p) || (value == 0)) {
        return 0;
    }
    while (*end == ' ' || *end == '\t') {
        ++end;
    }
    if ((*end == 'K') || (*end == 'k')) {
        value <<= 10;
    } else if ((*end == 'M') || (*end == 'm')) {
        value <<= 20;
    } else if ((*end == 'G') || (*end == 'g')) {
        value <<= 30;
    }
    return static_cast<std::uint64_t>(value);
}

// Parse the kernel's CPU list syntax, for example "0-5,12-17".
std::vector<int>
parse_cpu_list(const std::string& text)
{
    std::vector<int> cpus;
    const char* p = text.c_str();
    while (*p != '\0') {
        while (*p == ',' || std::isspace(static_cast<unsigned char>(*p)) != 0) {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        char* end = nullptr;
        const long first = std::strtol(p, &end, 10);
        if ((end == p) || (first < 0)) {
            break;
        }
        p = end;
        long last = first;
        if (*p == '-') {
            ++p;
            const long parsed = std::strtol(p, &end, 10);
            if ((end == p) || (parsed < first)) {
                break;
            }
            last = parsed;
            p = end;
        }
        last = std::min<long>(last, MAX_CPU_ID);
        for (long cpu = first; cpu <= last; ++cpu) {
            cpus.push_back(static_cast<int>(cpu));
        }
        if ((*p != '\0') && (*p != ',')
            && (std::isspace(static_cast<unsigned char>(*p)) == 0)) {
            break;
        }
    }
    std::sort(cpus.begin(), cpus.end());
    cpus.erase(std::unique(cpus.begin(), cpus.end()), cpus.end());
    return cpus;
}

std::vector<int>
allowed_cpus()
{
    std::vector<int> cpus;
    cpu_set_t set;
    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) == 0) {
        // Stop once every allowed CPU has been found instead of scanning the
        // whole CPU_SETSIZE mask (typically 1024 entries).
        const int allowed = CPU_COUNT(&set);
        for (int cpu = 0; cpu < CPU_SETSIZE
             && static_cast<int>(cpus.size()) < allowed; ++cpu) {
            if (CPU_ISSET(cpu, &set)) {
                cpus.push_back(cpu);
            }
        }
    }
    if (cpus.empty()) {
        const unsigned count = std::max(1U, std::thread::hardware_concurrency());
        for (unsigned cpu = 0; cpu < count; ++cpu) {
            cpus.push_back(static_cast<int>(cpu));
        }
    }
    return cpus;
}

struct CoreInfo
{
    std::vector<int> cpus;
    long long frequency{ 0 };
    long long capacity{ 0 };
};

bool
listed(const std::vector<int>& list, const std::vector<int>& cpus)
{
    for (int cpu : cpus) {
        if (std::binary_search(list.begin(), list.end(), cpu)) {
            return true;
        }
    }
    return false;
}

CpuTopology
detect_cpu_topology()
{
    const std::vector<int> cpus = allowed_cpus();

    CpuTopology topology;
    topology.logical = cpus.size();
    topology.physical = cpus.size();
    topology.performance = cpus.size();
    topology.efficiency = 0;

    // Group logical CPUs by physical core.  thread_siblings_list is unique per
    // core and does not rely on core_id, which repeats across big.LITTLE
    // clusters on some ARM systems.  Fall back to core_id/package, then treat
    // each logical CPU as its own core if the topology files are unavailable
    // (old kernels, unusual containers).
    std::vector<CoreInfo> cores;
    std::map<std::pair<long long, long long>, size_t> coreIndex;
    for (int cpu : cpus) {
        const std::string base = cpu_path(cpu);
        std::pair<long long, long long> key{ -1, -1 };

        std::string siblings;
        if (read_line(base + "/topology/thread_siblings_list", siblings)) {
            const std::vector<int> list = parse_cpu_list(siblings);
            if (!list.empty()) {
                key = std::make_pair(0, static_cast<long long>(list.front()));
            }
        }
        if (key.first < 0) {
            long long coreId = 0;
            long long packageId = 0;
            if (read_int(base + "/topology/core_id", coreId)
                && read_int(base + "/topology/physical_package_id", packageId)) {
                key = std::make_pair(
                    1, (packageId << 32) | (coreId & 0xffffffffLL));
            }
        }
        if (key.first < 0) {
            CoreInfo info;
            info.cpus.push_back(cpu);
            cores.push_back(std::move(info));
            continue;
        }

        const auto it = coreIndex.find(key);
        if (it == coreIndex.end()) {
            coreIndex.emplace(key, cores.size());
            CoreInfo info;
            info.cpus.push_back(cpu);
            cores.push_back(std::move(info));
        } else {
            cores[it->second].cpus.push_back(cpu);
        }
    }

    // Intel's hybrid PMU exposes the core classes directly.  This is the most
    // reliable signal when both files are present.
    std::string coreList;
    std::string atomList;
    std::vector<int> performanceCpus;
    std::vector<int> efficiencyCpus;
    if (!read_line("/sys/devices/cpu_core/cpus", coreList)) {
        (void)read_line("/sys/bus/event_source/devices/cpu_core/cpus", coreList);
    }
    if (!read_line("/sys/devices/cpu_atom/cpus", atomList)) {
        (void)read_line("/sys/bus/event_source/devices/cpu_atom/cpus", atomList);
    }
    performanceCpus = parse_cpu_list(coreList);
    efficiencyCpus = parse_cpu_list(atomList);
    const bool hasIntelClasses =
        !performanceCpus.empty() && !efficiencyCpus.empty();

    for (auto& core : cores) {
        for (int cpu : core.cpus) {
            const std::string base = cpu_path(cpu);
            long long value = 0;
            if (read_int(base + "/cpufreq/cpuinfo_max_freq", value)) {
                core.frequency = std::max(core.frequency, value);
            }
            if (read_int(base + "/cpu_capacity", value)) {
                core.capacity = std::max(core.capacity, value);
            }
        }
    }

    topology.physical = cores.size();

    // Shared last-level cache: index3 is the L3 on every platform that has
    // one.  Use the largest instance so a multi-socket machine is not
    // mistaken for a single small cache.
    for (const auto& core : cores) {
        if (core.cpus.empty()) {
            continue;
        }
        std::string size;
        if (read_line(cpu_path(core.cpus.front()) + "/cache/index3/size", size)) {
            topology.cacheBytes = std::max(topology.cacheBytes, parse_size_value(size));
        }
    }

    bool hybrid = false;
    if (hasIntelClasses) {
        size_t count = 0;
        for (const auto& core : cores) {
            if (listed(performanceCpus, core.cpus)) {
                ++count;
            }
        }
        if (count > 0) {
            topology.performance = count;
            hybrid = count < topology.physical;
        }
    } else {
        // ARM big.LITTLE and most x86 hybrid CPUs expose a capacity or a
        // maximum-frequency spread between performance and efficiency cores.
        const bool allCapacity =
            std::all_of(cores.begin(), cores.end(),
                        [](const CoreInfo& core) { return core.capacity > 0; });
        long long maxCapacity = 0;
        for (const auto& core : cores) {
            maxCapacity = std::max(maxCapacity, core.capacity);
        }
        if (allCapacity && (maxCapacity > 0)) {
            size_t count = 0;
            for (const auto& core : cores) {
                if (core.capacity * 10 >= maxCapacity * 9) {
                    ++count;
                }
            }
            if ((count > 0) && (count < topology.physical)) {
                topology.performance = count;
                hybrid = true;
            }
        }
        if (!hybrid) {
            const bool allFrequency =
                std::all_of(cores.begin(), cores.end(),
                            [](const CoreInfo& core) { return core.frequency > 0; });
            long long maxFrequency = 0;
            for (const auto& core : cores) {
                maxFrequency = std::max(maxFrequency, core.frequency);
            }
            if (allFrequency && (maxFrequency > 0)) {
                size_t count = 0;
                for (const auto& core : cores) {
                    if (core.frequency * 10 >= maxFrequency * 9) {
                        ++count;
                    }
                }
                if ((count > 0) && (count < topology.physical)) {
                    topology.performance = count;
                    hybrid = true;
                }
            }
        }
    }

    topology.performance = std::max<size_t>(1, topology.performance);
    if (topology.performance > topology.physical) {
        topology.performance = topology.physical;
    }
    topology.efficiency = hybrid
        ? topology.physical - topology.performance
        : 0;
    return topology;
}
#elif defined(_WIN32)
CpuTopology
detect_cpu_topology()
{
    CpuTopology topology;
    const DWORD active = GetActiveProcessorCount(ALL_PROCESSOR_GROUPS);
    const unsigned fallback = std::max(1U, std::thread::hardware_concurrency());
    topology.logical = active > 0 ? static_cast<size_t>(active) : fallback;
    topology.physical = topology.logical;
    topology.performance = topology.logical;

    DWORD length = 0;
    if (GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length)
        || (length == 0)) {
        return topology;
    }
    std::vector<unsigned char> buffer(length);
    auto* records = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
        buffer.data());
    if (!GetLogicalProcessorInformationEx(RelationProcessorCore, records, &length)) {
        return topology;
    }

    size_t cores = 0;
    BYTE highestClass = 0;
    std::vector<BYTE> classes;
    size_t offset = 0;
    while (offset < length) {
        const auto* record = reinterpret_cast<
            const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(buffer.data() + offset);
        if (record->Relationship == RelationProcessorCore) {
            ++cores;
            if (record->Processor.EfficiencyClass > highestClass) {
                highestClass = record->Processor.EfficiencyClass;
            }
            classes.push_back(record->Processor.EfficiencyClass);
        }
        if (record->Size == 0) {
            break;
        }
        offset += record->Size;
    }

    if (cores > 0) {
        topology.physical = cores;
    }

    DWORD cacheLength = 0;
    // The size query returns FALSE with ERROR_INSUFFICIENT_BUFFER and fills in
    // the required length.
    if (!GetLogicalProcessorInformationEx(RelationCache, nullptr, &cacheLength)
        && (cacheLength > 0)) {
        std::vector<unsigned char> cacheBuffer(cacheLength);
        if (GetLogicalProcessorInformationEx(
                RelationCache,
                reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(
                    cacheBuffer.data()),
                &cacheLength)) {
            size_t cacheOffset = 0;
            while (cacheOffset < cacheLength) {
                const auto* record = reinterpret_cast<
                    const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(
                        cacheBuffer.data() + cacheOffset);
                if ((record->Relationship == RelationCache)
                    && (record->Cache.Level == 3)) {
                    topology.cacheBytes = std::max<std::uint64_t>(
                        topology.cacheBytes, record->Cache.CacheSize);
                }
                if (record->Size == 0) {
                    break;
                }
                cacheOffset += record->Size;
            }
        }
    }

    if (cores == 0) {
        return topology;
    }
    topology.physical = cores;
    if (highestClass == 0) {
        topology.performance = cores;
    } else {
        topology.performance = static_cast<size_t>(std::count(
            classes.begin(), classes.end(), highestClass));
        if (topology.performance == 0) {
            topology.performance = cores;
        }
    }
    topology.performance = std::max<size_t>(1, topology.performance);
    if (topology.performance > topology.physical) {
        topology.performance = topology.physical;
    }
    topology.efficiency = topology.physical - topology.performance;
    return topology;
}
#elif defined(__APPLE__)
int
sysctl_int(const char* name, int fallback)
{
    int value = 0;
    size_t size = sizeof(value);
    if ((sysctlbyname(name, &value, &size, nullptr, 0) == 0) && (value > 0)) {
        return value;
    }
    return fallback;
}

CpuTopology
detect_cpu_topology()
{
    CpuTopology topology;
    const unsigned fallback = std::max(1U, std::thread::hardware_concurrency());
    topology.logical = static_cast<size_t>(
        sysctl_int("hw.logicalcpu", static_cast<int>(fallback)));
    topology.physical = static_cast<size_t>(
        sysctl_int("hw.physicalcpu", static_cast<int>(topology.logical)));

    {
        std::uint64_t cache = 0;
        size_t cacheSize = sizeof(cache);
        if (sysctlbyname("hw.l3cachesize", &cache, &cacheSize, nullptr, 0) != 0
            || cache == 0) {
            cache = 0;
            cacheSize = sizeof(cache);
            (void)sysctlbyname("hw.perflevel0.l3cachesize", &cache, &cacheSize,
                               nullptr, 0);
        }
        topology.cacheBytes = cache;
    }

    // Apple Silicon reports performance and efficiency clusters separately.
    const int performance = sysctl_int("hw.perflevel0.physicalcpu", 0);
    const int efficiency = sysctl_int("hw.perflevel1.physicalcpu", 0);
    if ((performance > 0) && (efficiency > 0)) {
        topology.performance = static_cast<size_t>(performance);
        topology.efficiency = static_cast<size_t>(efficiency);
    } else {
        topology.performance = topology.physical;
    }
    topology.performance = std::max<size_t>(1, topology.performance);
    if (topology.performance > topology.physical) {
        topology.performance = topology.physical;
    }
    return topology;
}
#else
CpuTopology
detect_cpu_topology()
{
    CpuTopology topology;
    const unsigned count = std::max(1U, std::thread::hardware_concurrency());
    topology.logical = count;
    topology.physical = count;
    topology.performance = count;
    return topology;
}
#endif

CpuTopology
fallback_topology() noexcept
{
    CpuTopology topology;
    const unsigned count = std::max(1U, std::thread::hardware_concurrency());
    topology.logical = count;
    topology.physical = count;
    topology.performance = count;
    return topology;
}
}  // namespace

const CpuTopology&
cpu_topology() noexcept
{
    static const CpuTopology topology = [] {
        try {
            return detect_cpu_topology();
        } catch (...) {
            return fallback_topology();
        }
    }();
    return topology;
}

void
print_cpu_topology(std::FILE* out)
{
    const CpuTopology& topology = cpu_topology();
    std::fprintf(out,
                 "logical cpus:              %zu\n"
                 "physical cores:            %zu\n"
                 "performance cores:         %zu\n"
                 "efficiency cores:          %zu\n"
                 "hybrid:                    %s\n",
                 topology.logical,
                 topology.physical,
                 topology.performance,
                 topology.efficiency,
                 topology.efficiency > 0 ? "yes" : "no");
    if (topology.cacheBytes > 0) {
        std::fprintf(out, "l3 cache:                  %.1f MiB\n",
                     static_cast<double>(topology.cacheBytes) / (1024.0 * 1024.0));
    }
    std::fprintf(out, "auto threads:              %zu\n",
                 std::min<std::size_t>(64, topology.logical));
}
}  // namespace pizi
