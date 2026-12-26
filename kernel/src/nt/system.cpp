// System information, time, locale, the object directory and miscellaneous services.
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

#include "../timezone.hpp"
#include "../boot.hpp"
#include "../fs.hpp"
#include "../hostinfo.hpp"
#include "../ke.hpp"
#include "../log.hpp"
#include "../registry.hpp"
#include "../syscall.hpp"
#include "../vm.hpp"
#include "../win32k/host.hpp"

namespace pn {

template <typename T>
static NTSTATUS put_fixed(u64 buf, u32 len, u32* ret, const T& v) {
    if (ret) *ret = sizeof(T);
    if (len < sizeof(T)) return st::INFO_LENGTH_MISMATCH;
    std::memcpy(gp<void>(buf), &v, sizeof(T));
    return st::SUCCESS;
}

struct SystemBasicInformation {
    u32 Reserved, TimerResolution, PageSize, NumberOfPhysicalPages, LowestPhysicalPageNumber,
        HighestPhysicalPageNumber, AllocationGranularity, pad;
    u64 MinimumUserModeAddress, MaximumUserModeAddress, ActiveProcessorsAffinityMask;
    u8 NumberOfProcessors;
    u8 pad2[7];
};
static_assert(sizeof(SystemBasicInformation) == 0x40);

static SystemBasicInformation basic_info() {
    SystemBasicInformation b{};
    b.TimerResolution = 156250;
    b.PageSize = 4096;
    u64 pages = static_cast<u64>(sysconf(_SC_PHYS_PAGES)) * (sysconf(_SC_PAGESIZE) / 4096);
    b.NumberOfPhysicalPages = static_cast<u32>(pages);
    b.LowestPhysicalPageNumber = 1;
    b.HighestPhysicalPageNumber = static_cast<u32>(pages);
    b.AllocationGranularity = 0x10000;
    b.MinimumUserModeAddress = 0x10000;
    b.MaximumUserModeAddress = AddressSpace::get().highest_user_address();
    b.ActiveProcessorsAffinityMask = g_config.cpus >= 64 ? ~0ull : (1ull << g_config.cpus) - 1;
    b.NumberOfProcessors = static_cast<u8>(g_config.cpus);
    return b;
}

// SystemProcessInformation (5), SystemExtendedProcessInformation (0x39) with more of each thread, and
// SystemBasicProcessInformation (0xFC) with little more than names: the session's processes, after the
// idle process and System.
enum class ProcessList { Full, Extended, Basic };
static NTSTATUS process_list(u64 buf, u32 len, u32* ret, ProcessList kind) {
    struct Entry {
        std::u16string name;
        u64 pid, parent;
        HostProcess host;
        u32 session = 0;
    };
    std::vector<Entry> all;
    Entry idle{u"", 0, 0, {}};
    u32 cpus = 0;
    for (const CpuTimes& t : cpu_times()) {
        idle.host.kernel += t.idle;
        idle.host.threads.push_back({cpus++ * 8ull, 0, t.idle, 0, true});
    }
    all.push_back(std::move(idle));
    for (const ke::StandIn& s : ke::stand_ins) {
        Entry e{s.name, s.pid, s.parent, {}};
        e.session = s.session;
        e.host.created = system_time_100ns() - interrupt_time_100ns();
        e.host.threads.push_back({s.pid + 4, 0, 0, e.host.created, false});
        all.push_back(std::move(e));
    }
    const size_t first = all.size();
    std::vector<int> host;
    {
        ke::Guard g;
        for (ke::Cell* c : ke::processes()) {
            std::u16string path(c->nt_path.begin(), c->nt_path.end());
            all.push_back({path.substr(path.rfind(u'\\') + 1), c->pid, c->parent, {}, 1});
            host.push_back(c->host_pid);
        }
    }
    for (size_t i = 0; i < host.size(); ++i) host_process(host[i], all[i + first].host, true);
    std::erase_if(all, [](const Entry& e) { return e.pid && e.host.threads.empty(); });

    if (kind == ProcessList::Basic) {  // {next, id, parent, a number no other process had, name}
        u32 need = 0;
        for (const Entry& e : all) need += static_cast<u32>((0x30 + (e.name.size() + 1) * 2 + 7) & ~7ull);
        if (ret) *ret = need;
        if (len < need) return st::INFO_LENGTH_MISMATCH;
        std::memset(gp<void>(buf), 0, need);
        u64 p = buf;
        for (const Entry& e : all) {
            const u32 size = static_cast<u32>((0x30 + (e.name.size() + 1) * 2 + 7) & ~7ull);
            *gp<u32>(p) = &e == &all.back() ? 0 : size;
            *gp<u64>(p + 8) = e.pid;
            *gp<u64>(p + 0x10) = e.parent;
            *gp<u64>(p + 0x18) = e.host.created + e.pid;
            if (!e.name.empty()) {
                std::memcpy(gp<void>(p + 0x30), e.name.c_str(), (e.name.size() + 1) * 2);
                auto* us = gp<UnicodeString>(p + 0x20);
                us->Length = static_cast<u16>(e.name.size() * 2);
                us->MaximumLength = static_cast<u16>(us->Length + 2);
                us->Buffer = p + 0x30;
            }
            p += size;
        }
        return st::SUCCESS;
    }
    const u32 per_thread = kind == ProcessList::Extended ? 0x88 : 0x50;
    auto size_of = [&](const Entry& e) {
        return static_cast<u32>((0x100 + e.host.threads.size() * per_thread + (e.name.size() + 1) * 2 + 7) & ~7ull);
    };
    u32 need = 0;
    for (const Entry& e : all) need += size_of(e);
    if (ret) *ret = need;
    if (len < need) return st::INFO_LENGTH_MISMATCH;
    std::memset(gp<void>(buf), 0, need);
    u64 p = buf;
    for (size_t i = 0; i < all.size(); ++i) {
        const Entry& e = all[i];
        const HostProcess& h = e.host;
        u32 size = size_of(e);
        *gp<u32>(p) = i + 1 < all.size() ? size : 0;
        *gp<u32>(p + 4) = *gp<u32>(p + 0x14) = static_cast<u32>(h.threads.size());
        *gp<u64>(p + 8) = h.private_size;                    // WorkingSetPrivateSize
        *gp<u64>(p + 0x18) = (h.user + h.kernel) * 200;      // CycleTime, at 2 GHz
        *gp<u64>(p + 0x20) = h.created;
        *gp<u64>(p + 0x28) = h.user;
        *gp<u64>(p + 0x30) = h.kernel;
        if (!e.name.empty()) {
            u64 text = p + 0x100 + h.threads.size() * per_thread;
            std::memcpy(gp<void>(text), e.name.c_str(), (e.name.size() + 1) * 2);
            auto* us = gp<UnicodeString>(p + 0x38);
            us->Length = static_cast<u16>(e.name.size() * 2);
            us->MaximumLength = static_cast<u16>(us->Length + 2);
            us->Buffer = text;
        }
        *gp<u32>(p + 0x48) = e.pid ? 8 : 0;  // BasePriority
        *gp<u64>(p + 0x50) = e.pid;
        *gp<u64>(p + 0x58) = e.parent;
        *gp<u32>(p + 0x60) = h.handles;
        *gp<u32>(p + 0x64) = e.session;  // SessionId
        *gp<u64>(p + 0x70) = *gp<u64>(p + 0x78) = h.virtual_size;
        *gp<u32>(p + 0x80) = h.faults;
        *gp<u64>(p + 0x88) = *gp<u64>(p + 0x90) = h.working_set;
        *gp<u64>(p + 0xB8) = *gp<u64>(p + 0xC0) = *gp<u64>(p + 0xC8) = h.private_size;
        *gp<u64>(p + 0xD0) = h.read_ops;
        *gp<u64>(p + 0xD8) = h.write_ops;
        *gp<u64>(p + 0xE8) = h.read_bytes;
        *gp<u64>(p + 0xF0) = h.write_bytes;
        u64 t = p + 0x100;
        for (const HostThread& th : h.threads) {
            *gp<u64>(t) = th.kernel;
            *gp<u64>(t + 8) = th.user;
            *gp<u64>(t + 0x10) = th.created;
            *gp<u64>(t + 0x28) = e.pid;
            *gp<u64>(t + 0x30) = th.tid;
            *gp<u32>(t + 0x38) = *gp<u32>(t + 0x3C) = e.pid ? 8 : 0;
            *gp<u32>(t + 0x44) = th.running ? 2 : 5;  // running, waiting
            *gp<u32>(t + 0x48) = th.running ? 0 : 6;  // for a user request
            t += per_thread;
        }
        p += size;
    }
    return st::SUCCESS;
}

static NTSTATUS system_info(u32 cls, u64 buf, u32 len, u32* ret) {
    switch (cls) {
        case 0x00:    // SystemBasicInformation
        case 0x3E:    // SystemEmulationBasicInformation
            return put_fixed(buf, len, ret, basic_info());
        case 0x01:    // SystemProcessorInformation
        case 0x3F: {  // SystemEmulationProcessorInformation
            const auto& ids = cpu_identities();
            u16 level = 0x0D, rev = 0x0001;
            if (!ids.empty() && ids[0].has_midr) {
                level = static_cast<u16>(ids[0].part);
                rev = static_cast<u16>((ids[0].variant << 8) | ids[0].revision);
            }
            struct {
                u16 Architecture, Level, Revision, MaximumProcessors;
                u32 FeatureBits;
            } p{12, level, rev, static_cast<u16>(g_config.cpus), 0};
            return put_fixed(buf, len, ret, p);
        }
        case 0x02: {  // SystemPerformanceInformation: zeros with plausible memory counts
            constexpr u32 n = 0x158;
            if (ret) *ret = n;
            if (len < n) return st::INFO_LENGTH_MISMATCH;
            std::memset(gp<void>(buf), 0, n);
            u64 pages = available_memory() / 4096;
            for (const CpuTimes& t : cpu_times()) *gp<u64>(buf) += t.idle;
            u64 total = static_cast<u64>(sysconf(_SC_PHYS_PAGES)) * (sysconf(_SC_PAGESIZE) / 4096);
            *gp<u32>(buf + 0x2C) = static_cast<u32>(pages);  // AvailablePages
            *gp<u32>(buf + 0x30) = static_cast<u32>(total - pages);  // CommittedPages
            *gp<u32>(buf + 0x34) = static_cast<u32>(total * 2);      // CommitLimit
            return st::SUCCESS;
        }
        case 0x03: {  // SystemTimeOfDayInformation
            struct {
                u64 BootTime, CurrentTime, TimeZoneBias;
                u32 TimeZoneId, Reserved;
                u64 BootTimeBias, SleepTimeBias;
            } t{};
            t.CurrentTime = system_time_100ns();
            t.BootTime = t.CurrentTime - interrupt_time_100ns();
            t.TimeZoneBias = static_cast<u64>(timezone_bias(t.TimeZoneId));
            return put_fixed(buf, len, ret, t);
        }
        case 0x05: return process_list(buf, len, ret, ProcessList::Full);
        case 0x39: return process_list(buf, len, ret, ProcessList::Extended);
        case 0xFC: return process_list(buf, len, ret, ProcessList::Basic);
        case 0x08: {  // SystemProcessorPerformanceInformation
            auto cpus = cpu_times();
            u32 n = static_cast<u32>(cpus.size()) * 0x30;
            if (ret) *ret = std::min(n, len / 0x30 * 0x30);
            if (len < 0x30) return st::INFO_LENGTH_MISMATCH;
            for (u32 i = 0; i < cpus.size() && (i + 1) * 0x30 <= len; ++i) {
                u64 v[6] = {cpus[i].idle, cpus[i].kernel + cpus[i].idle, cpus[i].user, 0, 0, 0};
                std::memcpy(gp<void>(buf + i * 0x30), v, sizeof v);
            }
            return st::SUCCESS;
        }
        case 0x53: {  // SystemProcessorIdleCycleTimeInformation
            auto cpus = cpu_times();
            u32 n = static_cast<u32>(cpus.size()) * 8;
            if (ret) *ret = n;
            if (len < n) return st::BUFFER_TOO_SMALL;
            for (u32 i = 0; i < cpus.size(); ++i) gp<u64>(buf)[i] = cpus[i].idle * 200;
            return st::SUCCESS;
        }
        case 0x67: {  // SystemCodeIntegrityInformation {Length, CodeIntegrityOptions}
            u32 v[2] = {8, 0};
            return put_fixed(buf, len, ret, v);
        }
        case 0x69: {  // SystemProcessorBrandString
            const std::string& brand = cpu_brand();
            const u32 need = static_cast<u32>(brand.size() + 1);
            if (ret) *ret = need;
            if (len < need) return st::INFO_LENGTH_MISMATCH;
            std::memcpy(gp<void>(buf), brand.c_str(), need);
            return st::SUCCESS;
        }
        case 0x1c:    // SystemTimeAdjustmentInformation {adjustment, increment, disabled}: 15.625 ms, none
            if (len < 12) return st::INFO_LENGTH_MISMATCH;
            gp<u32>(buf)[0] = gp<u32>(buf)[1] = 156250;
            gp<u32>(buf)[2] = 1;
            if (ret) *ret = 12;
            return st::SUCCESS;
        case 0x24: {  // SystemExceptionInformation
            u32 v[4] = {};
            return put_fixed(buf, len, ret, v);
        }
        case 0x2C:  // SystemCurrentTimeZoneInformation
        case 0x66: {  // SystemDynamicTimeZoneInformation
            u32 n = cls == 0x2C ? 0xAC : 0x1B0;
            if (ret) *ret = n;
            if (len < n) return st::INFO_LENGTH_MISMATCH;
            std::memset(gp<void>(buf), 0, n);
            const TimeZone& z = timezone();
            auto text = [&](u32 at, const std::u16string& t) { std::memcpy(gp<void>(buf + at), t.data(), 2 * t.size()); };
            *gp<i32>(buf) = z.bias;
            text(4, z.standard);
            std::memcpy(gp<void>(buf + 0x44), z.standard_date, 16);
            *gp<i32>(buf + 0x54) = z.standard_bias;
            text(0x58, z.daylight);
            std::memcpy(gp<void>(buf + 0x98), z.daylight_date, 16);
            *gp<i32>(buf + 0xA8) = z.daylight_bias;
            if (cls == 0x66) text(0xAC, z.key);
            return st::SUCCESS;
        }
        case 0x37:    // SystemNumaProcessorMap
        case 0x3C: {  // SystemNumaAvailableMemory
            constexpr u32 n = 0x408;
            if (ret) *ret = n;
            if (len < n) return st::INFO_LENGTH_MISMATCH;
            std::memset(gp<void>(buf), 0, n);
            *gp<u32>(buf) = 0;  // HighestNodeNumber: one node
            if (cls == 0x37) {
                *gp<u64>(buf + 8) = g_config.cpus >= 64 ? ~0ull : (1ull << g_config.cpus) - 1;  // GROUP_AFFINITY {Mask, Group 0}
            } else {
                *gp<u64>(buf + 8) = available_memory();
            }
            return st::SUCCESS;
        }
        case 0x3A:   // SystemRecommendedSharedDataAlignment
            return put_fixed<u32>(buf, len, ret, 64);
        case 0x23:   // SystemKernelDebuggerInformation {Enabled, NotPresent}
            return put_fixed<u16>(buf, len, ret, 0x0100);
        case 0x5A: {  // SystemBootEnvironmentInformation {BootIdentifier, FirmwareType, BootFlags}
            struct {
                u8 id[16];
                u32 firmware, pad;
                u64 flags;
            } b{{0x50, 0x4E, 0x54}, 2, 0, 0};  // UEFI
            return put_fixed(buf, len, ret, b);
        }
        case 0xB6: {  // SystemMemoryUsageInformation
            u64 total = static_cast<u64>(sysconf(_SC_PHYS_PAGES)) * sysconf(_SC_PAGESIZE);
            u64 free = available_memory();
            struct {
                u64 TotalPhysical, Available, ResidentAvailable, Committed, SharedCommitted, CommitLimit, PeakCommitment;
            } m{total, free, free, total - free, 0, total * 2, total - free};
            return put_fixed(buf, len, ret, m);
        }
        case 0xA4:   // SystemCodeIntegrityPolicyInformation: none
            if (len < 0x20) return st::INFO_LENGTH_MISMATCH;
            std::memset(gp<void>(buf), 0, 0x20);
            if (ret) *ret = 0x20;
            return st::SUCCESS;
        case 0x49: {  // SystemLogicalProcessorInformation {mask, relation, ...}: cores, caches, one package, one NUMA node
            struct LogicalProcessorInfo {
                u64 ProcessorMask;
                u32 Relationship;
                u32 pad;
                union {
                    struct { u8 Flags; } ProcessorCore;
                    struct { u32 NodeNumber; } NumaNode;
                    struct {
                        u8 Level;
                        u8 Associativity;
                        u16 LineSize;
                        u32 Size;
                        u32 Type;
                    } Cache;
                    u64 Reserved[2];
                };
            };
            static_assert(sizeof(LogicalProcessorInfo) == 0x20);
            static_assert(offsetof(LogicalProcessorInfo, Cache) == 0x10);
            const auto& caches = cpu_caches();
            const u32 n = g_config.cpus, count = n + 2 + static_cast<u32>(caches.size());
            const u32 need = count * static_cast<u32>(sizeof(LogicalProcessorInfo));
            const u64 all = n >= 64 ? ~0ull : (1ull << n) - 1;
            if (ret) *ret = need;
            if (len < need) return st::INFO_LENGTH_MISMATCH;
            auto* out = gp<LogicalProcessorInfo>(buf);
            std::memset(out, 0, need);
            u32 idx = 0;
            for (u32 i = 0; i < n; ++i) {
                out[idx].ProcessorMask = 1ull << i;
                out[idx].Relationship = 0;  // RelationProcessorCore
                ++idx;
            }
            for (const CpuCache& cc : caches) {
                out[idx].ProcessorMask = cc.mask;
                out[idx].Relationship = 2;  // RelationCache
                out[idx].Cache.Level = cc.level;
                out[idx].Cache.Associativity = cc.associativity;
                out[idx].Cache.LineSize = cc.line_size;
                out[idx].Cache.Size = cc.size;
                out[idx].Cache.Type = cc.type;
                ++idx;
            }
            out[idx].ProcessorMask = all;
            out[idx].Relationship = 3;  // RelationProcessorPackage
            ++idx;
            out[idx].ProcessorMask = all;
            out[idx].Relationship = 1;  // RelationNumaNode
            return st::SUCCESS;
        }
        case 0x32:   // SystemRangeStartInformation
            return put_fixed<u64>(buf, len, ret, 0xFFFF080000000000ull);
        case 0x6A:   // SystemManufacturingInformation-ish probes
        case 0x7E:
        case 0x8C:
        case 0x8F:   // SystemSecureBootPolicyInformation (called by wldp.dll)
        case 0xA6:   // SystemFlags2 and friends
        case 0xC5:   // SystemHypervisorSharedPageInformation (no hypervisor)
            return st::INVALID_INFO_CLASS;
    }
    PN_INFO("[system] NtQuerySystemInformation class 0x%x not supported", cls);
    return st::INVALID_INFO_CLASS;
}

NTSYS(NtQuerySystemInformation) { return system_info(c.arg32(0), c.arg(1), c.arg32(2), out_ptr<u32>(c.arg(3))); }

NTSYS(NtQuerySystemInformationEx) {
    u32 cls = c.arg32(0);
    u64 buf = c.arg(3);
    u32 len = c.arg32(4);
    u32* ret = out_ptr<u32>(c.arg(5));
    if (cls == 0xB5 || cls == 0xE6) {  // SystemSupportedProcessorArchitectures(2), for the process whose handle comes in
        // {Machine:16, KernelMode:1, UserMode:1, Native:1, Process:1, ...}, up to an empty entry: ARM64 only.
        if (ret) *ret = 8;
        if (len < 8) return st::BUFFER_TOO_SMALL;
        std::memset(gp<void>(buf), 0, std::min<u32>(len, 0x14));
        *gp<u32>(buf) = 0xFAA64;
        return st::SUCCESS;
    }
    if (cls == 0x6B) {  // SystemLogicalProcessorAndGroupInformation
        // SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX entries: a core per CPU, caches, one package,
        // one NUMA node and one group. Relations: 0 core, 1 NUMA node, 2 cache, 3 package, 4 group,
        // 6 NUMA node (Ex), 0xFFFF all of them.
        struct CacheRelationshipEx {
            u32 Relationship;
            u32 Size;
            u8 Level;
            u8 Associativity;
            u16 LineSize;
            u32 CacheSize;
            u32 Type;
            u8 Reserved[18];
            u16 GroupCount;
            u64 Mask;
            u16 Group;
            u16 GroupReserved[3];
        };
        static_assert(sizeof(CacheRelationshipEx) == 0x38);
        static_assert(offsetof(CacheRelationshipEx, GroupCount) == 0x26);
        static_assert(offsetof(CacheRelationshipEx, Mask) == 0x28);

        u32 rel = *gp<u32>(c.arg(1));
        PN_TRACE("    logical processor relation %u, buffer %u", rel, len);
        u32 n = g_config.cpus;
        u64 all_cpus = n >= 64 ? ~0ull : (1ull << n) - 1;
        constexpr u32 kCore = 0x30, kNode = 0x30, kCache = sizeof(CacheRelationshipEx), kGroup = 0x50;
        bool all = rel == 0xFFFF;
        bool cores = all || rel == 0, package = all || rel == 3, node = all || rel == 1 || rel == 6,
             cache = all || rel == 2, group = all || rel == 4;
        const std::vector<CpuCache> empty_caches;
        const auto& caches = cache ? cpu_caches() : empty_caches;
        u32 need = (cores ? kCore * n : 0) + (package ? kCore : 0) + (node ? kNode : 0) +
                   (cache ? kCache * static_cast<u32>(caches.size()) : 0) + (group ? kGroup : 0);
        if (ret) *ret = need;
        if (len < need) return st::INFO_LENGTH_MISMATCH;
        if (need) std::memset(gp<void>(buf), 0, need);
        u64 at = buf;
        // PROCESSOR_RELATIONSHIP {Flags, EfficiencyClass, Reserved[20], GroupCount, GroupMask[]}
        auto processor = [&](u32 relation, u64 mask, u8 eff = 0) {
            *gp<u32>(at) = relation;
            *gp<u32>(at + 4) = kCore;
            *gp<u8>(at + 9) = eff;
            *gp<u16>(at + 0x1E) = 1;
            *gp<u64>(at + 0x20) = mask;
            at += kCore;
        };
        if (cores) {
            // Distinguish big/prime clusters (e.g. SM8750 2+6 Oryon) by distinct max_mhz ascending.
            const auto& ids = cpu_identities();
            std::vector<u32> tiers;
            for (const auto& id : ids)
                if (id.max_mhz) tiers.push_back(id.max_mhz);
            std::sort(tiers.begin(), tiers.end());
            tiers.erase(std::unique(tiers.begin(), tiers.end()), tiers.end());
            for (u32 i = 0; i < n; ++i) {
                u8 eff = 0;
                if (i < ids.size() && tiers.size() > 1) {
                    auto it = std::lower_bound(tiers.begin(), tiers.end(), ids[i].max_mhz);
                    eff = static_cast<u8>(std::min<size_t>(it - tiers.begin(), 255));
                }
                processor(0, 1ull << i, eff);
            }
        }
        if (cache) {
            for (const CpuCache& cc : caches) {
                CacheRelationshipEx e{};
                e.Relationship = 2;  // RelationCache
                e.Size = kCache;
                e.Level = cc.level;
                e.Associativity = cc.associativity;
                e.LineSize = cc.line_size;
                e.CacheSize = cc.size;
                e.Type = cc.type;
                e.GroupCount = 1;
                e.Mask = cc.mask;
                std::memcpy(gp<void>(at), &e, sizeof e);
                at += kCache;
            }
        }
        if (package) processor(3, all_cpus);
        if (node) {
            // NUMA_NODE_RELATIONSHIP {NodeNumber, Reserved[18], GroupCount, GroupMask[]}
            *gp<u32>(at) = rel == 6 ? 6 : 1;
            *gp<u32>(at + 4) = kNode;
            *gp<u32>(at + 8) = 0;
            *gp<u16>(at + 0x1E) = 1;
            *gp<u64>(at + 0x20) = all_cpus;
            at += kNode;
        }
        if (group) {
            // GROUP_RELATIONSHIP {MaximumGroupCount, ActiveGroupCount, Reserved[20], GroupInfo[]}
            *gp<u32>(at) = 4;
            *gp<u32>(at + 4) = kGroup;
            *gp<u16>(at + 8) = 1;
            *gp<u16>(at + 10) = 1;
            gp<u8>(at + 0x20)[0] = static_cast<u8>(n);  // GroupInfo[0].MaximumProcessorCount
            gp<u8>(at + 0x20)[1] = static_cast<u8>(n);  // ActiveProcessorCount
            *gp<u64>(at + 0x48) = all_cpus;             // ActiveProcessorMask
        }
        return st::SUCCESS;
    }
    return system_info(cls, buf, len, ret);
}

NTSYS(NtSetSystemInformation) { return st::SUCCESS; }

// ---- time ---------------------------------------------------------------------------------

NTSYS(NtQuerySystemTime) {
    *gp<u64>(c.arg(0)) = system_time_100ns();
    return st::SUCCESS;
}

NTSYS(NtQueryPerformanceCounter) {
    *gp<u64>(c.arg(0)) = performance_counter();
    if (c.arg(1)) *gp<u64>(c.arg(1)) = performance_frequency();
    return st::SUCCESS;
}

NTSYS(NtQueryTimerResolution) {
    *gp<u32>(c.arg(0)) = 156250;
    *gp<u32>(c.arg(1)) = 5000;
    *gp<u32>(c.arg(2)) = 156250;
    return st::SUCCESS;
}

NTSYS(NtSetTimerResolution) {
    if (c.arg(2)) *gp<u32>(c.arg(2)) = c.arg32(0);
    return st::SUCCESS;
}

// ---- locale -------------------------------------------------------------------------------

NTSYS(NtQueryDefaultLocale) {
    *gp<u32>(c.arg(1)) = g_config.lcid;
    return st::SUCCESS;
}
NTSYS(NtSetDefaultLocale) { return st::SUCCESS; }
NTSYS(NtQueryDefaultUILanguage) {
    *gp<u16>(c.arg(0)) = static_cast<u16>(g_config.lcid);
    return st::SUCCESS;
}
NTSYS(NtQueryInstallUILanguage) {
    *gp<u16>(c.arg(0)) = static_cast<u16>(g_config.lcid);
    return st::SUCCESS;
}
NTSYS(NtSetDefaultUILanguage) { return st::SUCCESS; }

static u64 map_system32_file(const std::string& name, u64* size_out) {
    ResolvedPath rp;
    if (!nt_success(resolve_nt_path(u"\\??\\C:\\Windows\\System32\\" + widen(name), rp)) || !rp.exists) return 0;
    int fd = ::open(rp.host.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat sb;
    fstat(fd, &sb);
    u64 base = 0;
    NTSTATUS s = AddressSpace::get().map_view(base, sb.st_size, MEM_MAPPED, PAGE_READONLY, fd, 0, false, nullptr);
    ::close(fd);
    if (!nt_success(s)) return 0;
    if (size_out) *size_out = sb.st_size;
    return base;
}

NTSYS(NtInitializeNlsFiles) {
    u64 size = 0;
    u64 base = map_system32_file("locale.nls", &size);
    if (!base) return st::OBJECT_NAME_NOT_FOUND;
    *gp<u64>(c.arg(0)) = base;
    if (c.arg(1)) *gp<u32>(c.arg(1)) = g_config.lcid;
    if (c.arg(2)) *gp<u64>(c.arg(2)) = 0;
    return st::SUCCESS;
}

NTSYS(NtGetNlsSectionPtr) {
    u32 type = c.arg32(0), id = c.arg32(1);
    std::string name;
    if (type == 11) {
        name = "C_" + std::to_string(id) + ".NLS";
    } else if (type == 9) {
        name = "SortDefault.nls";
    } else if (type == 12) {
        name = "normnfc.nls";
        if (id == 2) name = "normnfd.nls";
        if (id == 5) name = "normnfkc.nls";
        if (id == 6) name = "normnfkd.nls";
        if (id == 13) name = "normidna.nls";
    } else {
        PN_INFO("[nls] section type %u id %u not supported", type, id);
        return st::OBJECT_NAME_NOT_FOUND;
    }
    u64 size = 0;
    u64 base = map_system32_file(name, &size);
    if (!base) {
        PN_INFO("[nls] %s not found", name.c_str());
        return st::OBJECT_NAME_NOT_FOUND;
    }
    *gp<u64>(c.arg(3)) = base;
    if (c.arg(4)) *gp<u64>(c.arg(4)) = size;
    return st::SUCCESS;
}

NTSYS(NtGetMUIRegistryInfo) { return st::OBJECT_NAME_NOT_FOUND; }

// ---- the object directory -------------------------------------------------------------------

static std::shared_ptr<Object> directory(const std::u16string& path) {
    auto o = Namespace::get().lookup(path);
    if (o) return o;
    auto d = std::make_shared<Generic>(ObjType::Directory);
    d->name = path;
    std::shared_ptr<Object> existing;
    Namespace::get().insert(path, d, existing);
    return Namespace::get().lookup(path);
}

void ensure_namespace() {
    static bool done = false;
    if (done) return;
    done = true;
    for (const char16_t* d : {u"\\", u"\\BaseNamedObjects", u"\\Sessions", u"\\Sessions\\1",
                              u"\\Sessions\\1\\BaseNamedObjects", u"\\Sessions\\1\\Windows", u"\\Device",
                              u"\\GLOBAL??", u"\\??", u"\\RPC Control", u"\\Windows", u"\\KernelObjects", u"\\Callback",
                              u"\\Sessions\\BNOLINKS", u"\\KnownDlls",
                              u"\\Security", u"\\DriverStore", u"\\DriverStore\\Nodes"})
        directory(d);
    std::shared_ptr<Object> ex;
    Namespace::get().insert(u"\\Sessions\\1\\BaseNamedObjects\\Global",
                            std::make_shared<SymbolicLink>(u"\\BaseNamedObjects"), ex);
    Namespace::get().insert(u"\\Sessions\\1\\BaseNamedObjects\\Local",
                            std::make_shared<SymbolicLink>(u"\\Sessions\\1\\BaseNamedObjects"), ex);
    Namespace::get().insert(u"\\Sessions\\1\\BaseNamedObjects\\Session",
                            std::make_shared<SymbolicLink>(u"\\Sessions\\1\\BaseNamedObjects"), ex);
    Namespace::get().insert(u"\\BaseNamedObjects\\Global", std::make_shared<SymbolicLink>(u"\\BaseNamedObjects"), ex);
    Namespace::get().insert(u"\\BaseNamedObjects\\Local", std::make_shared<SymbolicLink>(u"\\BaseNamedObjects"), ex);
    // Drive letters and volume names are links to volumes. The files on them are found without these.
    for (auto& v : volumes())
        for (const std::u16string& name : {v.drive(), v.name()})
            for (const char16_t* d : {u"\\??\\", u"\\GLOBAL??\\"})
                Namespace::get().insert(d + name, std::make_shared<SymbolicLink>(v.device()), ex);
    // The loader reads the directory of known DLLs from here; their sections are optional.
    // The memory manager's conditions: memory is never low and never plentiful to the limit.
    static std::vector<std::shared_ptr<Object>> conditions;
    for (const char16_t* n : {u"LowMemoryCondition", u"HighMemoryCondition", u"LowPagedPoolCondition", u"HighPagedPoolCondition",
                              u"LowNonPagedPoolCondition", u"HighNonPagedPoolCondition", u"LowCommitCondition",
                              u"HighCommitCondition", u"MaximumCommitCondition", u"MemoryErrors"}) {
        auto e = std::make_shared<Event>(true, n[0] == u'H' && n[4] != u'C');
        conditions.push_back(e);
        Namespace::get().insert(std::u16string(u"\\KernelObjects\\") + n, e, ex);
    }
    // lsass tells the security reference monitor through it that it is there.
    ke::permanent_event(u"\\SECURITY\\LSA_AUTHENTICATION_INITIALIZED");
    // The local session manager's, for who wants to ask it something.
    ResolvedPath lsm;
    if (nt_success(resolve_nt_path(u"\\SystemRoot\\System32\\lsm.dll", lsm)) && lsm.exists) ke::permanent_event(u"\\BaseNamedObjects\\TermSrvReadyEvent");
    Namespace::get().insert(u"\\KnownDlls\\KnownDllPath", std::make_shared<SymbolicLink>(u"C:\\Windows\\System32"), ex);
}

NTSYS(NtOpenDirectoryObject) {
    ensure_namespace();
    std::u16string path;
    NTSTATUS s = object_path(c.arg(2), path);
    if (!nt_success(s)) return s;
    auto o = Namespace::get().lookup(path);
    if (!o && ke::has_directory(path)) o = directory(path);
    if (!o) {
        PN_INFO("[object] directory %s not found", narrow(path).c_str());
        return st::OBJECT_NAME_NOT_FOUND;
    }
    if (o->type == ObjType::SymbolicLink) o = Namespace::get().lookup(static_cast<SymbolicLink*>(o.get())->target);
    if (!o || o->type != ObjType::Directory) return st::OBJECT_TYPE_MISMATCH;
    *gp<u64>(c.arg(0)) = handles().insert(o, c.arg32(1));
    return st::SUCCESS;
}

NTSYS(NtCreateDirectoryObject) {
    ensure_namespace();
    std::u16string path;
    NTSTATUS s = object_path(c.arg(2), path);
    if (!nt_success(s)) return s;
    if (path.empty()) {
        *gp<u64>(c.arg(0)) = handles().insert(std::make_shared<Generic>(ObjType::Directory), c.arg32(1));
        return st::SUCCESS;
    }
    bool there = Namespace::get().lookup(path) != nullptr || ke::has_directory(path);
    if (there && !(gp<ObjectAttributes>(c.arg(2))->Attributes & OBJ_OPENIF)) return st::OBJECT_NAME_COLLISION;
    ke::add_directory(path);
    *gp<u64>(c.arg(0)) = handles().insert(directory(path), c.arg32(1));
    if (there) return st::OBJECT_NAME_EXISTS;
    return st::SUCCESS;
}

NTSYS(NtCreateDirectoryObjectEx) { return sys_NtCreateDirectoryObject(c); }

// Private namespaces are directories that a boundary (a name, and accounts one must belong to) stands
// for instead of a path. Everyone here belongs to every boundary: the whole description is the name.
static std::u16string private_namespace(u64 boundary) {
    if (!boundary) return {};
    auto* b = gp<u32>(boundary);  // version, items, total size, flags
    u32 size = b[2];
    if (b[0] != 1 || size < 16 || size > 0x10000) return {};
    u64 hash = 0xCBF29CE484222325ull;
    for (u32 i = 0; i < size; ++i) hash = (hash ^ gp<u8>(boundary)[i]) * 0x100000001B3ull;
    char name[32];
    std::snprintf(name, sizeof name, "%016llx", (unsigned long long)hash);
    return u"\\PrivateNamespace\\" + widen(name);
}

// NtCreatePrivateNamespace(handle*, access, attributes, boundary)
NTSYS(NtCreatePrivateNamespace) {
    ensure_namespace();
    std::u16string path = private_namespace(c.arg(3));
    if (path.empty()) return st::INVALID_PARAMETER;
    if (ke::has_directory(path)) return st::OBJECT_NAME_COLLISION;
    ke::add_directory(path);
    *gp<u64>(c.arg(0)) = handles().insert(directory(path), c.arg32(1));
    return st::SUCCESS;
}

NTSYS(NtOpenPrivateNamespace) {
    ensure_namespace();
    std::u16string path = private_namespace(c.arg(3));
    if (path.empty()) return st::INVALID_PARAMETER;
    if (!ke::has_directory(path)) return st::OBJECT_NAME_NOT_FOUND;
    *gp<u64>(c.arg(0)) = handles().insert(directory(path), c.arg32(1));
    return st::SUCCESS;
}

NTSYS(NtDeletePrivateNamespace) {
    NTSTATUS s;
    auto d = ref_as<Generic>(c.arg(0), ObjType::Directory, s);
    if (!d) return s;
    ke::remove_directory(d->name);
    return st::SUCCESS;
}

NTSYS(NtOpenSymbolicLinkObject) {
    ensure_namespace();
    std::u16string path;
    NTSTATUS s = object_path(c.arg(2), path);
    if (!nt_success(s)) return s;
    auto o = Namespace::get().lookup(path);
    if (!o) return st::OBJECT_NAME_NOT_FOUND;
    if (o->type != ObjType::SymbolicLink) return st::OBJECT_TYPE_MISMATCH;
    *gp<u64>(c.arg(0)) = handles().insert(o, c.arg32(1));
    return st::SUCCESS;
}

NTSYS(NtQuerySymbolicLinkObject) {
    NTSTATUS s;
    auto l = ref_as<SymbolicLink>(c.arg(0), ObjType::SymbolicLink, s);
    if (!l) return s;
    auto* us = gp<UnicodeString>(c.arg(1));
    u32 need = static_cast<u32>(l->target.size() * 2);
    if (c.arg(2)) *gp<u32>(c.arg(2)) = need + 2;
    if (us->MaximumLength < need) return st::BUFFER_TOO_SMALL;
    std::memcpy(gp<void>(us->Buffer), l->target.data(), need);
    us->Length = static_cast<u16>(need);
    if (us->MaximumLength >= need + 2) *gp<char16_t>(us->Buffer + need) = 0;
    return st::SUCCESS;
}

NTSYS(NtCreateSymbolicLinkObject) {
    std::u16string path;
    NTSTATUS s = object_path(c.arg(2), path);
    if (!nt_success(s)) return s;
    auto l = std::make_shared<SymbolicLink>(read_ustr(c.arg(3)));
    std::shared_ptr<Object> ex;
    if (!path.empty() && !Namespace::get().insert(path, l, ex)) return st::OBJECT_NAME_COLLISION;
    *gp<u64>(c.arg(0)) = handles().insert(l, c.arg32(1));
    return st::SUCCESS;
}

// NtQueryDirectoryObject(DirectoryHandle, Buffer, Length, ReturnSingleEntry, RestartScan, Context, ReturnLength)
// The buffer gets OBJECT_DIRECTORY_INFORMATION {Name, TypeName} entries, an empty one, then the strings.
NTSYS(NtQueryDirectoryObject) {
    NTSTATUS s;
    auto dir = ref_as<Generic>(c.arg(0), ObjType::Directory, s);
    if (!dir) return s;
    u64 buf = c.arg(1);
    u32 len = c.arg32(2);
    u32* context = gp<u32>(c.arg(5));
    u32* ret = out_ptr<u32>(c.arg(6));
    std::map<std::u16string, ObjType> all;
    for (auto& [n, o] : Namespace::get().list(dir->name)) all[n] = o->type;
    for (auto& [n, t] : ke::names_in(dir->name)) all[n] = t;
    std::vector<std::pair<std::u16string, std::u16string>> pick;
    u32 at = c.flag(4) ? 0 : *context, need = sizeof(UnicodeString) * 2;
    if (at >= all.size()) {
        // The buffer still gets its closing empty entry, by which callers find the end.
        if (len >= need) std::memset(gp<void>(buf), 0, need);
        return st::NO_MORE_ENTRIES;
    }
    bool more = false;
    for (auto it = std::next(all.begin(), at); it != all.end(); ++it) {
        std::u16string type = widen(type_name(it->second));
        u32 n = static_cast<u32>(sizeof(UnicodeString) * 2 + it->first.size() * 2 + type.size() * 2 + 4);
        if (need + n > len) {
            more = true;
            need += pick.empty() ? n : 0;
            break;
        }
        need += n;
        pick.emplace_back(it->first, type);
        if (c.flag(3)) break;
    }
    if (ret) *ret = need;
    if (pick.empty()) return st::BUFFER_TOO_SMALL;
    u64 entry = buf, text = buf + (pick.size() + 1) * sizeof(UnicodeString) * 2;
    auto put = [&](const std::u16string& v) {
        auto* us = gp<UnicodeString>(entry);
        us->Length = static_cast<u16>(v.size() * 2);
        us->MaximumLength = static_cast<u16>(us->Length + 2);
        us->Buffer = text;
        std::memcpy(gp<void>(text), v.c_str(), v.size() * 2 + 2);
        text += v.size() * 2 + 2;
        entry += sizeof(UnicodeString);
    };
    for (auto& [n, t] : pick) put(n), put(t);
    std::memset(gp<void>(entry), 0, sizeof(UnicodeString) * 2);
    *context = at + static_cast<u32>(pick.size());
    return more ? st::MORE_ENTRIES : st::SUCCESS;
}

// ---- tracing, telemetry, licensing -------------------------------------------------------

// NtTraceControl(Code, In, InLength, Out, OutLength, ReturnLength). Nobody ever listens to a trace,
// but services do not start when they cannot register to write one.
NTSYS(NtTraceControl) {
    switch (c.arg32(0)) {
        case 0x0F: {  // register a provider: its handle, and that it is not enabled
            u64 out = c.arg(3);
            if (!out || c.arg32(4) < 0xA0) return st::BUFFER_TOO_SMALL;
            *gp<u64>(out + 0x18) = handles().insert(std::make_shared<Event>(true, false), 0x1F0003);
            if (c.arg(5)) *gp<u32>(c.arg(5)) = 0xA0;
            return st::SUCCESS;
        }
        // Trace sessions. No events flow through them, but whoever makes one, or asks for one of those
        // Windows starts with (the event log service does), finds it there. The buffer is a
        // WMI_LOGGER_INFORMATION; the session's number goes to Wnode.HistoricalContext.
        case 1: case 3: case 4: case 5: {  // start, query, update, flush
            const u64 in = c.arg(1), out = c.arg(3);
            if (!in || !out || c.arg32(2) < 0xB0 || c.arg32(4) < 0xB0) return st::BUFFER_TOO_SMALL;
            if (out != in) std::memmove(gp<void>(out), gp<void>(in), std::min(c.arg32(2), c.arg32(4)));
            const std::u16string name = upcase(read_ustr(in + 0x90));
            PN_INFO("[trace] session '%s', code %u", narrow(name).c_str(), c.arg32(0));
            if (c.arg32(0) != 1 && name.rfind(u"EVENTLOG-", 0) != 0 && !*gp<u64>(in + 8)) return 0xC0000296;  // STATUS_WMI_INSTANCE_NOT_FOUND
            if (!*gp<u64>(out + 8)) *gp<u64>(out + 8) = 0x10 + (std::hash<std::u16string>{}(name) & 0x1F);
            u32* w = gp<u32>(out);
            if (!w[12]) w[12] = 64;                         // BufferSize, KB
            if (!w[13]) w[13] = 2, w[14] = 32;              // buffers
            w[22] = w[23] = w[13];                          // NumberOfBuffers, FreeBuffers
            if (c.arg(5)) *gp<u32>(c.arg(5)) = c.arg32(4);
            return st::SUCCESS;
        }
        case 2:  // stop
            return st::SUCCESS;
        case 0xC: {  // a new activity id
            if (!c.arg(3) || c.arg32(4) < 16) return st::BUFFER_TOO_SMALL;
            static std::atomic<u32> n{0};
            u32* id = gp<u32>(c.arg(3));
            id[0] = ++n, id[1] = static_cast<u32>(process().pid), id[2] = 0, id[3] = 0x504E54;
            if (c.arg(5)) *gp<u32>(c.arg(5)) = 16;
            return st::SUCCESS;
        }
        case 0x18:  // lsass: the security log's provider
        case 0x1B:  // the event to signal when a trace wants something from this process
        case 0x1E:  // provider traits
            return st::SUCCESS;
    }
    PN_INFO("[trace] control code %x not supported", c.arg32(0));
    return st::NOT_SUPPORTED;
}
NTSYS(NtTraceEvent) { return st::SUCCESS; }
// NtQueryLicenseValue(Name, Type, Data, DataSize, ResultSize): what this edition of Windows has, from
// the table its image keeps in ProductOptions\ProductPolicy: a header of 20 bytes, then for each value
// its size, those of name and data, the type, flags, name and data.
NTSYS(NtQueryLicenseValue) {
    std::u16string want = upcase(read_ustr(c.arg(0)));
    PN_TRACE("    license value %s", narrow(want).c_str());
    RegistryLock lk;
    std::shared_ptr<RegNode> key;
    if (!nt_success(reg_open(u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Control\\ProductOptions", false, key))) return st::OBJECT_NAME_NOT_FOUND;
    const RegValue* policy = reg_value(*key, u"ProductPolicy");
    if (!policy) return st::OBJECT_NAME_NOT_FOUND;
    const std::vector<u8>& d = policy->data;
    struct Entry {
        u16 size, name, type, data;
        u32 flags, reserved;
    };
    for (size_t at = 20; at + sizeof(Entry) <= d.size();) {
        Entry e;
        memcpy(&e, &d[at], sizeof e);
        if (e.size < sizeof e + e.name + e.data || at + e.size > d.size()) break;
        std::u16string name(e.name / 2, 0);
        memcpy(name.data(), &d[at + sizeof e], name.size() * 2);
        if (upcase(name) == want) {
            if (c.arg(1)) *gp<u32>(c.arg(1)) = e.type;
            if (c.arg(4)) *gp<u32>(c.arg(4)) = e.data;
            if (c.arg32(3) < e.data) return st::BUFFER_TOO_SMALL;
            if (c.arg(2)) memcpy(gp<u8>(c.arg(2)), &d[at + sizeof e + e.name], e.data);
            return st::SUCCESS;
        }
        at += e.size;
    }
    return st::OBJECT_NAME_NOT_FOUND;
}
NTSYS(NtQueryDebugFilterState) { return 0; }  // FALSE
NTSYS(NtManageHotPatch) { return st::NOT_SUPPORTED; }
// NtPowerInformation(Level, In, InLength, Out, OutLength): Android looks after power. ProcessorInformation
// returns per-CPU nominal/current clock speeds (Task Manager reads Base speed from MaxMhz); a request to
// keep the machine or a process awake gets a handle that does nothing, other questions get zeros
// (no battery, no sleep states), and orders are obeyed by doing nothing.
NTSYS(NtPowerInformation) {
    u32 level = c.arg32(0), len = c.arg(3) ? c.arg32(4) : 0;
    PN_TRACE("    power level 0x%x, %u bytes in, %u out", level, c.arg32(2), len);
    if (level == 0x0B) {  // ProcessorInformation -> PROCESSOR_POWER_INFORMATION[]
        if (c.arg(1) && c.arg32(2) >= 2 && *gp<u16>(c.arg(1)) != 0) return st::INVALID_PARAMETER;
        struct ProcessorPowerInfo {
            u32 Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState;
        };
        static_assert(sizeof(ProcessorPowerInfo) == 24);
        auto cpus = cpu_times();
        const u32 need = static_cast<u32>(cpus.size() * sizeof(ProcessorPowerInfo));
        if (!c.arg(3) || len < need) return st::BUFFER_TOO_SMALL;
        auto* out = gp<ProcessorPowerInfo>(c.arg(3));
        for (u32 i = 0; i < cpus.size(); ++i) {
            out[i] = {i, cpus[i].max_mhz, cpus[i].mhz, cpus[i].max_mhz, 1, 0};
        }
        return st::SUCCESS;
    }
    if (len) std::memset(gp<void>(c.arg(3)), 0, len);
    if ((level == 0x3A || level == 0x2B) && len >= 8)
        *gp<u64>(c.arg(3)) = handles().insert(std::make_shared<Event>(true, false), 0x1F0003);
    return st::SUCCESS;
}
NTSYS(NtQuerySystemEnvironmentValueEx) { return 0xC0000100; }  // STATUS_VARIABLE_NOT_FOUND

NTSYS(NtAllocateUuids) {
    static std::atomic<u64> seq{0};
    u64 t = system_time_100ns();
    *gp<u64>(c.arg(0)) = t;
    *gp<u32>(c.arg(1)) = 1;
    *gp<u32>(c.arg(2)) = static_cast<u32>(seq++);
    if (c.arg(3)) std::memcpy(gp<void>(c.arg(3)), "POCKET", 6);
    return st::SUCCESS;
}

NTSYS(NtDisplayString) {
    std::string s = narrow(read_ustr(c.arg(0)));
    logf("[display] %s", s.c_str());
    return st::SUCCESS;
}

NTSYS(NtRaiseHardError) {
    // (ErrorStatus, NumberOfParameters, UnicodeStringParameterMask, Parameters, ResponseOption, Response)
    std::string params;
    u32 n = std::min<u32>(c.arg32(1), 4);
    for (u32 i = 0; i < n && c.arg(3); ++i) {
        char b[24];
        std::snprintf(b, sizeof(b), " %llx", (unsigned long long)gp<u64>(c.arg(3))[i]);
        params += b;
    }
    logf("[hard error] status 0x%x%s%s", c.arg32(0), params.empty() ? "" : ", parameters", params.c_str());
    if (g_verbose >= 1) {
        dump_state(c.uc, 0);
        // What was called before is still below the stack pointer: signed return addresses show where the error came from.
        std::string old;
        u64 sp = c.uc->uc_mcontext.sp;
        for (u64 at = sp - 0x1800; at < sp; at += 8) {
            u64 v = *gp<u64>(at), plain = v & 0x7FFFFFFFFFull;
            if (v >> 39 == 0 || v >> 55 == 0x1FF || plain < 0x10000 || (plain & 3)) continue;
            char b[24];
            std::snprintf(b, sizeof b, " %llx", (unsigned long long)plain);
            old += b;
        }
        logf("  returned from:%s", old.c_str());
        log_recent_syscalls(400);
    }
    if (c.arg(5)) *gp<u32>(c.arg(5)) = 1;  // OptionOk... ResponseReturnToCaller
    return st::SUCCESS;
}

// The process's WNF notification event: we deliver no notifications, so remembering nothing is enough.

// The UI language is the boot language and never changes.
NTSYS(NtIsUILanguageComitted) { return st::SUCCESS; }

// The application compatibility cache is empty.
NTSYS(NtApphelpCacheControl) { return 0xC0000225; }  // STATUS_NOT_FOUND

// NtShutdownSystem(action): halt 0, reboot 1, power off 2. Whoever calls has asked the programs before.
NTSYS(NtShutdownSystem) {
    PN_INFO("[system] shutting down (%u)", c.arg32(0));
    win32k::end_session(c.arg32(0) == 1);
    return st::SUCCESS;
}

// ---- what only services ask for ---------------------------------------------------------------

NTSYS(NtInitializeRegistry) { return st::SUCCESS; }
NTSYS(NtSetUuidSeed) { return st::SUCCESS; }
NTSYS(NtLoadDriver) {
    PN_INFO("[system] no driver %s", narrow(read_ustr(c.arg(0))).c_str());
    return st::OBJECT_NAME_NOT_FOUND;
}
NTSYS(NtUnloadDriver) { return st::OBJECT_NAME_NOT_FOUND; }
NTSYS(NtSetSystemEnvironmentValue) { return st::NOT_SUPPORTED; }
NTSYS(NtSetSystemEnvironmentValueEx) { return st::NOT_SUPPORTED; }

// Transactions. What is done in one takes effect at once, and cannot be taken back.
NTSYS(NtCreateTransaction) {
    *gp<u64>(c.arg(0)) = handles().insert(std::make_shared<Event>(true, false), c.arg32(1));
    return st::SUCCESS;
}
NTSYS(NtCreateRegistryTransaction) {
    *gp<u64>(c.arg(0)) = handles().insert(std::make_shared<Event>(true, false), c.arg32(1));
    return st::SUCCESS;
}
NTSYS(NtCommitRegistryTransaction) { return st::SUCCESS; }
NTSYS(NtRollbackRegistryTransaction) { return st::NOT_SUPPORTED; }
NTSYS(NtCommitTransaction) { return st::SUCCESS; }
NTSYS(NtRollbackTransaction) { return st::NOT_SUPPORTED; }

}  // namespace pn
