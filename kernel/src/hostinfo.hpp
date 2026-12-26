// What the phone's Linux knows of processors and processes, in Windows' units.
#pragma once
#include <string>
#include <vector>

#include "nt.hpp"

namespace pn {

struct CpuTimes {
    u64 idle = 0, user = 0, kernel = 0;  // 100 ns; kernel without idle
    u32 mhz = 0, max_mhz = 0;            // now, and the most it can do
};
// Of every processor. Android keeps /proc/stat from apps; the idle time is then from cpuidle.
std::vector<CpuTimes> cpu_times();

struct CpuIdentity {
    u32 implementer = 0;   // MIDR_EL1[31:24], e.g. 0x51 Qualcomm, 0x41 ARM
    u32 architecture = 8;  // ARMv8 (64-bit)
    u32 variant = 0;       // MIDR_EL1[23:20]
    u32 part = 0;          // MIDR_EL1[15:4], e.g. 0x001 Oryon
    u32 revision = 0;      // MIDR_EL1[3:0]
    u32 max_mhz = 2000;    // static maximum clock (MHz)
    bool has_midr = false;
    u64 midr() const {
        return (u64{implementer & 0xFFu} << 24) | (u64{variant & 0xFu} << 20) |
               (0xFull << 16) | (u64{part & 0xFFFu} << 4) | u64{revision & 0xFu};
    }
};

struct CpuCache {
    u8 level = 0;          // 1, 2, 3
    u8 associativity = 0;  // ways, or 0xFF if fully associative / unknown
    u16 line_size = 64;    // bytes
    u32 size = 0;          // bytes
    u32 type = 0;          // PROCESSOR_CACHE_TYPE: 0 Unified, 1 Instruction, 2 Data, 3 Trace
    u64 mask = 0;          // logical CPUs sharing this cache
};

const std::string& cpu_brand();
const std::string& device_manufacturer();
const std::string& device_model();
const std::vector<CpuIdentity>& cpu_identities();
const std::vector<CpuCache>& cpu_caches();

struct HostThread {
    u64 tid = 0;  // Windows'
    u64 user = 0, kernel = 0, created = 0;
    bool running = false;
};
struct HostProcess {
    u64 user = 0, kernel = 0, created = 0;  // 100 ns; created: a system time
    u64 virtual_size = 0, working_set = 0, private_size = 0;
    u64 read_ops = 0, write_ops = 0, read_bytes = 0, write_bytes = 0;
    u32 faults = 0, handles = 0;
    std::vector<HostThread> threads;
};
// Bytes that programs can still have; includes what Linux only caches.
u64 available_memory();

bool host_process(int host_pid, HostProcess& out, bool with_threads);

}  // namespace pn
