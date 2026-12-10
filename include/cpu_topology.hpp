// CPU topology detection for automatic thread counts.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

namespace pizi
{
struct CpuTopology
{
    std::size_t logical{ 1 };
    std::size_t physical{ 1 };
    std::size_t performance{ 1 };
    std::size_t efficiency{ 0 };
    // Size of one shared last-level cache instance in bytes, or 0 when it
    // could not be detected.
    std::uint64_t cacheBytes{ 0 };
};

// Topology of the CPUs this process is allowed to run on.  Cached after the
// first call; detection failures fall back to hardware_concurrency() as both
// the logical and physical count.
const CpuTopology& cpu_topology() noexcept;

// Human-readable topology description, used by --cpus and -v.
void print_cpu_topology(std::FILE* out);
}  // namespace pizi
