#include "hostinfo.hpp"

#include <dirent.h>
#include <fcntl.h>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#endif
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "boot.hpp"

namespace pn {

namespace {

std::string slurp(const char* path) {
    std::string out;
    int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return out;
    char buf[4096];
    ssize_t n;
    while ((n = ::read(fd, buf, sizeof buf)) > 0) out.append(buf, static_cast<size_t>(n));
    ::close(fd);
    return out;
}

template <typename... A>
std::string slurpf(const char* format, A... a) {
    char path[160];
    std::snprintf(path, sizeof path, format, a...);
    return slurp(path);
}

std::string trim(std::string s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    size_t i = 0;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return i ? s.substr(i) : s;
}

std::string prop(const char* name) {
#ifdef __ANDROID__
    char buf[PROP_VALUE_MAX] = {};
    int n = __system_property_get(name, buf);
    if (n > 0) return trim(std::string(buf, static_cast<size_t>(n)));
#else
    (void)name;
#endif
    return {};
}

bool starts_with_ci(const std::string& s, const std::string& prefix) {
    if (prefix.empty() || s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i)
        if (std::tolower(static_cast<unsigned char>(s[i])) != std::tolower(static_cast<unsigned char>(prefix[i]))) return false;
    return true;
}

u32 khz_to_mhz(const std::string& s) {
    unsigned long khz = std::strtoul(s.c_str(), nullptr, 10);
    return khz ? static_cast<u32>((khz + 500) / 1000) : 0;
}

u32 read_max_mhz(u32 cpu) {
    u32 mhz = khz_to_mhz(slurpf("/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_max_freq", cpu));
    if (!mhz) mhz = khz_to_mhz(slurpf("/sys/devices/system/cpu/cpu%u/cpufreq/scaling_max_freq", cpu));
    return mhz;
}

u32 read_cur_mhz(u32 cpu) {
    u32 mhz = khz_to_mhz(slurpf("/sys/devices/system/cpu/cpu%u/cpufreq/scaling_cur_freq", cpu));
    if (!mhz) mhz = khz_to_mhz(slurpf("/sys/devices/system/cpu/cpu%u/cpufreq/cpuinfo_cur_freq", cpu));
    return mhz;
}

u16 ctr_line_size(bool icache) {
#ifdef __aarch64__
    u64 ctr = 0;
    asm volatile("mrs %0, ctr_el0" : "=r"(ctr));
    u32 log2_words = static_cast<u32>((ctr >> (icache ? 0 : 16)) & 0xFu);
    if (log2_words <= 10) return static_cast<u16>(4u << log2_words);
#else
    (void)icache;
#endif
    return 64;
}

u32 parse_cache_size(const std::string& s) {
    char* end = nullptr;
    unsigned long long v = std::strtoull(s.c_str(), &end, 10);
    if (!v || !end) return 0;
    if (*end == 'K' || *end == 'k') v *= 1024ull;
    else if (*end == 'M' || *end == 'm') v *= 1024ull * 1024ull;
    else if (*end == 'G' || *end == 'g') v *= 1024ull * 1024ull * 1024ull;
    return v > 0xFFFFFFFFull ? 0xFFFFFFFFu : static_cast<u32>(v);
}

u64 parse_cpu_list(const std::string& s, u32 limit) {
    u64 mask = 0;
    const char* p = s.c_str();
    while (*p) {
        while (*p && (*p == ',' || std::isspace(static_cast<unsigned char>(*p)))) ++p;
        if (!*p) break;
        char* end = nullptr;
        unsigned long a = std::strtoul(p, &end, 10);
        if (end == p) break;
        unsigned long b = a;
        if (*end == '-') {
            p = end + 1;
            b = std::strtoul(p, &end, 10);
            if (end == p) break;
        }
        for (unsigned long cpu = a; cpu <= b && cpu < limit && cpu < 64; ++cpu) mask |= 1ull << cpu;
        p = end;
    }
    return mask;
}

u64 parse_cpu_map(const std::string& s, u32 limit) {
    std::string hex;
    for (char c : s)
        if (std::isxdigit(static_cast<unsigned char>(c))) hex.push_back(c);
    if (hex.empty()) return 0;
    if (hex.size() > 16) hex = hex.substr(hex.size() - 16);
    u64 mask = std::strtoull(hex.c_str(), nullptr, 16);
    if (limit < 64) mask &= (1ull << limit) - 1;
    return mask;
}

u64 ticks(u64 n) {
    static const u64 hz = static_cast<u64>(sysconf(_SC_CLK_TCK));
    return n * (10'000'000 / hz);
}

// The numbers of a stat line from the state on, which is field 3.
bool stat_fields(const std::string& s, char& state, u64 (&f)[53]) {
    size_t p = s.rfind(')');
    if (p == std::string::npos || p + 2 >= s.size()) return false;
    state = s[p + 2];
    const char* at = s.c_str() + p + 3;
    for (int i = 4; i < 53; ++i) {
        char* end;
        f[i] = strtoull(at, &end, 10);
        if (end == at) break;
        at = end;
    }
    return true;
}

u64 number_after(const std::string& s, const char* name) {
    size_t p = s.find(name);
    return p == std::string::npos ? 0 : strtoull(s.c_str() + p + std::strlen(name), nullptr, 10);
}

u64 created_at(u64 start_ticks) {
    return system_time_100ns() - interrupt_time_100ns() + ticks(start_ticks);
}

}  // namespace

const std::string& cpu_brand() {
    static const std::string brand = [] {
        std::string mfg = prop("ro.soc.manufacturer");
        if (mfg == "QTI") mfg = "Qualcomm";
        std::string model = prop("ro.soc.model");
        if (model.empty()) model = prop("ro.board.platform");
        if (!model.empty()) {
            if (!mfg.empty() && !starts_with_ci(model, mfg)) return mfg + " " + model;
            return model;
        }
        return std::string("ARM64 Processor");
    }();
    return brand;
}

const std::string& device_manufacturer() {
    static const std::string mfg = [] {
        std::string s = prop("ro.product.manufacturer");
        return s.empty() ? std::string("PocketNT") : s;
    }();
    return mfg;
}

const std::string& device_model() {
    static const std::string model = [] {
        std::string s = prop("ro.product.model");
        return s.empty() ? std::string("Android device") : s;
    }();
    return model;
}

const std::vector<CpuIdentity>& cpu_identities() {
    static const std::vector<CpuIdentity> ids = [] {
        std::vector<CpuIdentity> out(g_config.cpus);
        std::string text = slurp("/proc/cpuinfo");
        size_t pos = 0;
        u32 cur = ~0u;
        while (pos < text.size()) {
            size_t nl = text.find('\n', pos);
            std::string line = text.substr(pos, nl == std::string::npos ? std::string::npos : nl - pos);
            pos = nl == std::string::npos ? text.size() : nl + 1;
            size_t colon = line.find(':');
            if (colon == std::string::npos) continue;
            std::string key = trim(line.substr(0, colon));
            std::string val = trim(line.substr(colon + 1));
            if (key == "processor") {
                cur = static_cast<u32>(std::strtoul(val.c_str(), nullptr, 10));
            } else if (cur < out.size()) {
                if (key == "CPU implementer") {
                    out[cur].implementer = static_cast<u32>(std::strtoul(val.c_str(), nullptr, 0));
                    out[cur].has_midr = true;
                } else if (key == "CPU architecture") {
                    out[cur].architecture = static_cast<u32>(std::strtoul(val.c_str(), nullptr, 0));
                } else if (key == "CPU variant") {
                    out[cur].variant = static_cast<u32>(std::strtoul(val.c_str(), nullptr, 0));
                } else if (key == "CPU part") {
                    out[cur].part = static_cast<u32>(std::strtoul(val.c_str(), nullptr, 0));
                } else if (key == "CPU revision") {
                    out[cur].revision = static_cast<u32>(std::strtoul(val.c_str(), nullptr, 0));
                }
            }
        }
        // Populate static max_mhz per core and backfill offline CPUs from any known sibling.
        u32 fallback_mhz = 0;
        const CpuIdentity* known_midr = nullptr;
        for (u32 i = 0; i < out.size(); ++i) {
            out[i].max_mhz = read_max_mhz(i);
            if (out[i].max_mhz && !fallback_mhz) fallback_mhz = out[i].max_mhz;
            if (out[i].has_midr) known_midr = &out[i];
        }
        if (!fallback_mhz) fallback_mhz = 2000;
        for (u32 i = 0; i < out.size(); ++i) {
            if (!out[i].max_mhz) out[i].max_mhz = fallback_mhz;
            if (!out[i].has_midr && known_midr) {
                out[i].implementer = known_midr->implementer;
                out[i].architecture = known_midr->architecture;
                out[i].variant = known_midr->variant;
                out[i].part = known_midr->part;
                out[i].revision = known_midr->revision;
                out[i].has_midr = true;
            }
        }
        return out;
    }();
    return ids;
}

const std::vector<CpuCache>& cpu_caches() {
    static const std::vector<CpuCache> caches = [] {
        std::vector<CpuCache> out;
        const u32 n = std::min<u32>(g_config.cpus, 64);
        for (u32 i = 0; i < n; ++i) {
            for (u32 j = 0; j < 8; ++j) {
                std::string lvl_s = trim(slurpf("/sys/devices/system/cpu/cpu%u/cache/index%u/level", i, j));
                if (lvl_s.empty()) break;
                unsigned long level = std::strtoul(lvl_s.c_str(), nullptr, 10);
                if (!level || level > 3) continue;
                u32 size = parse_cache_size(trim(slurpf("/sys/devices/system/cpu/cpu%u/cache/index%u/size", i, j)));
                if (!size) continue;
                std::string type_s = trim(slurpf("/sys/devices/system/cpu/cpu%u/cache/index%u/type", i, j));
                u32 type = 0;  // CacheUnified
                if (type_s == "Instruction") type = 1;
                else if (type_s == "Data") type = 2;
                else if (type_s == "Trace") type = 3;
                unsigned long line = std::strtoul(slurpf("/sys/devices/system/cpu/cpu%u/cache/index%u/coherency_line_size", i, j).c_str(), nullptr, 10);
                unsigned long ways = std::strtoul(slurpf("/sys/devices/system/cpu/cpu%u/cache/index%u/ways_of_associativity", i, j).c_str(), nullptr, 10);
                u64 mask = parse_cpu_list(slurpf("/sys/devices/system/cpu/cpu%u/cache/index%u/shared_cpu_list", i, j), n);
                if (!mask) mask = parse_cpu_map(slurpf("/sys/devices/system/cpu/cpu%u/cache/index%u/shared_cpu_map", i, j), n);
                if (!mask) mask = 1ull << i;
                bool dup = false;
                for (const CpuCache& existing : out) {
                    if (existing.level == level && existing.type == type && existing.mask == mask) {
                        dup = true;
                        break;
                    }
                }
                if (dup) continue;
                CpuCache c;
                c.level = static_cast<u8>(level);
                c.associativity = (ways > 0 && ways < 0xFF) ? static_cast<u8>(ways) : 0xFF;
                c.line_size = line ? static_cast<u16>(line) : ctr_line_size(type == 1);
                c.size = size;
                c.type = type;
                c.mask = mask;
                out.push_back(c);
            }
        }
        return out;
    }();
    return caches;
}

std::vector<CpuTimes> cpu_times() {
    const auto& ids = cpu_identities();
    std::vector<CpuTimes> out(g_config.cpus);
    std::string stat = slurp("/proc/stat");
    u64 up = interrupt_time_100ns();
    for (u32 i = 0; i < out.size(); ++i) {
        CpuTimes& t = out[i];
        char name[16];
        std::snprintf(name, sizeof name, "\ncpu%u ", i);
        size_t p = stat.find(name);
        if (p != std::string::npos) {
            unsigned long long v[7] = {};
            std::sscanf(stat.c_str() + p + std::strlen(name), "%llu %llu %llu %llu %llu %llu %llu", v, v + 1, v + 2, v + 3,
                        v + 4, v + 5, v + 6);
            t.user = ticks(v[0] + v[1]);
            t.kernel = ticks(v[2] + v[5] + v[6]);
            t.idle = ticks(v[3] + v[4]);
        } else {
            for (int k = 0; k < 8; ++k) {
                std::string s = slurpf("/sys/devices/system/cpu/cpu%u/cpuidle/state%d/time", i, k);
                if (s.empty()) break;
                t.idle += strtoull(s.c_str(), nullptr, 10) * 10;
            }
            if (!t.idle) t.idle = up;  // unknown: looks idle
            t.idle = std::min(t.idle, up);
            t.user = up - t.idle;
        }
        t.max_mhz = i < ids.size() ? ids[i].max_mhz : 2000;
        t.mhz = read_cur_mhz(i);
        if (!t.mhz) t.mhz = t.max_mhz;
    }
    return out;
}

bool host_process(int pid, HostProcess& out, bool with_threads) {
    char state;
    u64 f[53] = {};
    if (!stat_fields(slurpf("/proc/%d/stat", pid), state, f)) return false;
    out.user = ticks(f[14]);
    out.kernel = ticks(f[15]);
    out.created = created_at(f[22]);
    out.virtual_size = f[23];
    out.faults = static_cast<u32>(f[10] + f[12]);
    std::string status = slurpf("/proc/%d/status", pid);
    out.working_set = number_after(status, "VmRSS:") * 1024;
    out.private_size = number_after(status, "RssAnon:") * 1024 + number_after(status, "VmSwap:") * 1024;
    std::string io = slurpf("/proc/%d/io", pid);
    out.read_ops = number_after(io, "syscr:");
    out.write_ops = number_after(io, "syscw:");
    out.read_bytes = number_after(io, "rchar:");
    out.write_bytes = number_after(io, "wchar:");
    char path[64];
    std::snprintf(path, sizeof path, "/proc/%d/fd", pid);
    if (DIR* d = opendir(path)) {
        while (dirent* e = readdir(d)) out.handles += e->d_name[0] != '.';
        closedir(d);
    }
    if (!with_threads) return true;
    std::snprintf(path, sizeof path, "/proc/%d/task", pid);
    if (DIR* d = opendir(path)) {
        while (dirent* e = readdir(d)) {
            int tid = atoi(e->d_name);
            u64 g[53] = {};
            if (!tid || !stat_fields(slurpf("/proc/%d/task/%d/stat", pid, tid), state, g)) continue;
            out.threads.push_back({static_cast<u64>(tid) * 8 + 4, ticks(g[14]), ticks(g[15]), created_at(g[22]), state == 'R'});
        }
        closedir(d);
    }
    return true;
}

u64 available_memory() {
    unsigned long long kb = 0;
    if (FILE* f = std::fopen("/proc/meminfo", "re")) {
        char line[128];
        while (std::fgets(line, sizeof line, f))
            if (std::sscanf(line, "MemAvailable: %llu", &kb) == 1) break;
        std::fclose(f);
    }
    return kb ? kb * 1024 : static_cast<u64>(sysconf(_SC_AVPHYS_PAGES)) * sysconf(_SC_PAGESIZE);
}

}  // namespace pn
