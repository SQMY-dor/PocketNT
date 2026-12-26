// Process creation: everything the Windows kernel prepares before the first instruction of
// ntdll!LdrInitializeThunk runs.
#include "boot.hpp"
#include "console.hpp"
#include "registry.hpp"
#include "oldcpu.hpp"
#include "spawn.hpp"

#include <asm/hwcap.h>
#include <filesystem>
#include <asm/hwcap.h>
#include <fcntl.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <thread>

#include "file.hpp"
#include "fs.hpp"
#include "image.hpp"
#include "debug.hpp"
#include "ke.hpp"
#include "log.hpp"
#include "nt/accounts.hpp"
#include "timezone.hpp"
#include "nt/token.hpp"
#include "syscall.hpp"
#include "vm.hpp"

namespace pn {

BootConfig g_config;

// ---- KUSER_SHARED_DATA --------------------------------------------------------------------

namespace kusd {
constexpr u32 TickCountMultiplier = 0x004, InterruptTime = 0x008, SystemTime = 0x014,
              TimeZoneBias = 0x020, TimeZoneId = 0x240, ImageNumberLow = 0x02C, ImageNumberHigh = 0x02E, NtSystemRoot = 0x030, NtBuildNumber = 0x260,
              NtProductType = 0x264, ProductTypeIsValid = 0x268, NativeProcessorArchitecture = 0x26A,
              NtMajorVersion = 0x26C, NtMinorVersion = 0x270, ProcessorFeatures = 0x274, SuiteMask = 0x2D0,
              ActiveConsoleId = 0x2D8, CyclesPerYield = 0x2D6, NumberOfPhysicalPages = 0x2E8, QpcFrequency = 0x300,
              FullNumberOfPhysicalPages = 0x310, TickCount = 0x320,
              Cookie = 0x330, ActiveProcessorCount = 0x3C0, ActiveGroupCount = 0x3C4,
              QpcBypassEnabled = 0x3C6, QpcShift = 0x3C7;
}

static u8* g_kusd_rw = nullptr;  // the kernel's writable alias of the shared page

constexpr u64 kEpochDelta = 116444736000000000ull;  // 1601-01-01 to 1970-01-01 in 100 ns

static u64 now_100ns(clockid_t clk) {
    timespec ts;
    clock_gettime(clk, &ts);
    return static_cast<u64>(ts.tv_sec) * 10000000ull + ts.tv_nsec / 100;
}

u64 system_time_100ns() { return now_100ns(CLOCK_REALTIME) + kEpochDelta; }
u64 interrupt_time_100ns() { return now_100ns(CLOCK_BOOTTIME); }

static void put_ksystem_time(u8* at, u64 v) {
    // Readers retry until High1Time == High2Time.
    auto* p = reinterpret_cast<volatile u32*>(at);
    p[2] = static_cast<u32>(v >> 32);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p[0] = static_cast<u32>(v);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    p[1] = static_cast<u32>(v >> 32);
}

static void update_kusd() {
    u64 it = interrupt_time_100ns();
    put_ksystem_time(g_kusd_rw + kusd::InterruptTime, it);
    put_ksystem_time(g_kusd_rw + kusd::SystemTime, system_time_100ns());
    // TickCount counts 15.625 ms ticks; TickCountMultiplier scales them to milliseconds.
    u64 ticks = it / 156250;
    put_ksystem_time(g_kusd_rw + kusd::TickCount, ticks);
}

static void update_timezone() {
    u32 id;
    put_ksystem_time(g_kusd_rw + kusd::TimeZoneBias, static_cast<u64>(timezone_bias(id)));
    *reinterpret_cast<u32*>(g_kusd_rw + kusd::TimeZoneId) = id;
}

// One page for the whole session, so that only one thread has to keep the time in it.
static void map_kusd() {
    void* p = mmap(nullptr, kPage, PROT_READ | PROT_WRITE, MAP_SHARED, win32k::kTimeFd, 0);
    if (p == MAP_FAILED) fatal("cannot map the time: %s", strerror(errno));
    g_kusd_rw = static_cast<u8*>(p);
}

void keep_time(const std::atomic<u32>& microseconds) {
    map_kusd();
    for (;;) {
        update_kusd();
        usleep(microseconds);
    }
}

// Every process writes the same here, but for the cookie.
static void setup_kusd() {
    const int fd = win32k::kTimeFd;
    map_kusd();
    u64 at = kUserSharedData;
    if (!nt_success(AddressSpace::get().map_view(at, kPage, MEM_PRIVATE, PAGE_READONLY, fd, 0, true, nullptr)))
        fatal("cannot map KUSER_SHARED_DATA at 0x7FFE0000");

    u8* k = g_kusd_rw;
    *reinterpret_cast<u32*>(k + kusd::TickCountMultiplier) = 0x0FA00000;
    *reinterpret_cast<u16*>(k + kusd::ImageNumberLow) = 0xAA64;
    *reinterpret_cast<u16*>(k + kusd::ImageNumberHigh) = 0xAA64;
    const char16_t* root = u"C:\\Windows";
    std::memcpy(k + kusd::NtSystemRoot, root, 2 * std::char_traits<char16_t>::length(root));
    *reinterpret_cast<u32*>(k + kusd::NtBuildNumber) = g_config.build;
    *reinterpret_cast<u32*>(k + kusd::NtProductType) = 1;  // NtProductWinNt
    k[kusd::ProductTypeIsValid] = 1;
    *reinterpret_cast<u16*>(k + kusd::NativeProcessorArchitecture) = 12;  // PROCESSOR_ARCHITECTURE_ARM64
    *reinterpret_cast<u32*>(k + kusd::NtMajorVersion) = 10;
    *reinterpret_cast<u32*>(k + kusd::NtMinorVersion) = 0;
    // PF_* feature flags: baseline ARM64 features plus optional ISA features probed from Linux AT_HWCAP
    // (masked by processor_features() when POCKETNT_OLD_CPU=1). Accurate probing matters on Qualcomm Oryon
    // (SM8750 / ARMv8.7-A, has LSE2/DP/JSCVT/LRCPC, no SVE) as well as older ARMv8.0-8.2 SoCs.
    for (int f : {2, 12, 18, 19, 23, 24, 25, 26, 27, 29}) k[kusd::ProcessorFeatures + f] = 1;
    const unsigned long has = processor_features(), crypto = HWCAP_AES | HWCAP_PMULL | HWCAP_SHA1 | HWCAP_SHA2;
#ifndef HWCAP_USCAT
    constexpr unsigned long HWCAP_USCAT = 1UL << 25;
#endif
    const struct {
        int flag;
        unsigned long needs;
    } optional[] = {
        {30, crypto},          // PF_ARM_V8_CRYPTO_INSTRUCTIONS_AVAILABLE
        {31, HWCAP_CRC32},     // PF_ARM_V8_CRC32_INSTRUCTIONS_AVAILABLE
        {34, HWCAP_ATOMICS},   // PF_ARM_V81_ATOMIC_INSTRUCTIONS_AVAILABLE
        {43, HWCAP_ASIMDDP},   // PF_ARM_V82_DP_INSTRUCTIONS_AVAILABLE
        {44, HWCAP_JSCVT},     // PF_ARM_V83_JSCVT_INSTRUCTIONS_AVAILABLE
        {45, HWCAP_LRCPC},     // PF_ARM_V83_LRCPC_INSTRUCTIONS_AVAILABLE
        {62, HWCAP_USCAT},     // PF_ARM_LSE2_AVAILABLE
    };
    for (auto& f : optional) k[kusd::ProcessorFeatures + f.flag] = (has & f.needs) == f.needs;
    *reinterpret_cast<u32*>(k + kusd::SuiteMask) = 0x110;  // single user terminal server
    *reinterpret_cast<u32*>(k + kusd::ActiveConsoleId) = 1;
    // Spin-wait backoff divides by this; Windows measures it at boot.
    *reinterpret_cast<u16*>(k + kusd::CyclesPerYield) = 10;
    const u64 phys_pages = static_cast<u64>(sysconf(_SC_PHYS_PAGES)) * (sysconf(_SC_PAGESIZE) / 4096);
    *reinterpret_cast<u32*>(k + kusd::NumberOfPhysicalPages) = static_cast<u32>(phys_pages);
    *reinterpret_cast<u64*>(k + kusd::FullNumberOfPhysicalPages) = phys_pages;
    // Programs ask for the performance counter thousands of times a second: ntdll reads the processor's own, without a
    // system call, where this says so. QpcBias stays 0.
    *reinterpret_cast<u64*>(k + kusd::QpcFrequency) = performance_frequency();
    k[kusd::QpcShift] = 0;
    k[kusd::QpcBypassEnabled] = counter_frequency() != 0;
    u32 none = 0;
    __atomic_compare_exchange_n(reinterpret_cast<u32*>(k + kusd::Cookie), &none,
                                static_cast<u32>(now_100ns(CLOCK_MONOTONIC) * 2654435761u) | 1, false, __ATOMIC_SEQ_CST,
                                __ATOMIC_SEQ_CST);
    *reinterpret_cast<u32*>(k + kusd::ActiveProcessorCount) = g_config.cpus;
    k[kusd::ActiveGroupCount] = 1;
    update_kusd();
    std::thread([] {
        for (;; sleep(60)) update_timezone();  // daylight saving time may begin or end
    }).detach();
}

// ---- helpers ------------------------------------------------------------------------------

static u64 alloc_guest(u64 size, u32 prot = PAGE_READWRITE) {
    u64 base = 0, sz = size;
    if (!nt_success(AddressSpace::get().allocate(base, sz, MEM_RESERVE | MEM_COMMIT, prot))) fatal("out of memory");
    return base;
}

static u64 load_file_readonly(const std::string& host, u64* size_out = nullptr) {
    int fd = ::open(host.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    struct stat sb;
    fstat(fd, &sb);
    u64 base = alloc_guest(std::max<u64>(sb.st_size, 1));
    u64 off = 0;
    while (off < static_cast<u64>(sb.st_size)) {
        ssize_t n = pread(fd, gp<void>(base + off), sb.st_size - off, off);
        if (n <= 0) break;
        off += n;
    }
    close(fd);
    u64 b = base, s = std::max<u64>(sb.st_size, 1);
    u32 old;
    AddressSpace::get().protect(b, s, PAGE_READONLY, old);
    if (size_out) *size_out = sb.st_size;
    return base;
}

static std::string system32_file(const char* name) {
    ResolvedPath rp;
    resolve_nt_path(u"\\??\\C:\\Windows\\System32\\" + widen(name), rp);
    return rp.exists ? rp.host : std::string();
}

static void put_ustr(u64 at, u64& pool, const std::u16string& s) {
    auto* us = gp<UnicodeString>(at);
    us->Length = static_cast<u16>(s.size() * 2);
    us->MaximumLength = static_cast<u16>(s.size() * 2 + 2);
    us->Buffer = pool;
    std::memcpy(gp<void>(pool), s.data(), s.size() * 2);
    *gp<char16_t>(pool + s.size() * 2) = 0;
    pool += align_up(s.size() * 2 + 2, 8);
}

std::shared_ptr<Section> open_image_section(const std::u16string& nt_path, NTSTATUS& status) {
    ResolvedPath rp;
    status = resolve_nt_path(nt_path, rp);
    if (!nt_success(status)) return nullptr;
    if (!rp.exists) {
        status = st::OBJECT_NAME_NOT_FOUND;
        return nullptr;
    }
    int fd = ::open(rp.host.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        status = st::ACCESS_DENIED;
        return nullptr;
    }
    auto sec = std::make_shared<Section>();
    sec->image = true;
    sec->use_file(fd);
    sec->host_path = rp.host;
    sec->nt_path = nt_path;
    sec->attrs = SEC_IMAGE;
    sec->prot = PAGE_EXECUTE_WRITECOPY;
    status = read_image_info(fd, sec->img);
    if (!nt_success(status)) return nullptr;
    sec->size = sec->img.size_of_image;
    return sec;
}

// ---- threads ------------------------------------------------------------------------------

namespace teb {
constexpr u32 ExceptionList = 0x0, StackBase = 0x8, StackLimit = 0x10, Self = 0x30, ClientId = 0x40,
              Peb = 0x60, CurrentLocale = 0x108, ActivationStack = 0x290, ActivationContextStackPointer = 0x2C8,
              GdiTebBatch = 0x2F0, RealClientId = 0x7D8, StaticUnicodeString = 0x1258, StaticUnicodeBuffer = 0x1268,
              DeallocationStack = 0x1478, SameTebFlags = 0x17EE;
}

NTSTATUS setup_thread_memory(Thread* th, u64 reserve, u64 commit) {
    (void)commit;
    auto& as = AddressSpace::get();
    u64 t = 0, ts = 0x2000;
    NTSTATUS s = as.allocate(t, ts, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!nt_success(s)) return s;
    if (!reserve) reserve = 1 << 20;
    reserve = align_up(reserve, kAllocationGranularity);
    u64 sb = 0, ss = reserve;
    s = as.allocate(sb, ss, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!nt_success(s)) return s;
    th->teb = t;
    th->stack_alloc = sb;
    th->stack_base = sb + ss;

    std::memset(gp<void>(t), 0, 0x2000);
    *gp<u64>(t + teb::ExceptionList) = 0;
    *gp<u64>(t + teb::StackBase) = sb + ss;
    *gp<u64>(t + teb::StackLimit) = sb;
    *gp<u64>(t + teb::Self) = t;
    *gp<u64>(t + teb::ClientId) = process().pid;
    *gp<u64>(t + teb::ClientId + 8) = th->tid;
    *gp<u64>(t + teb::RealClientId) = process().pid;
    *gp<u64>(t + teb::RealClientId + 8) = th->tid;
    *gp<u64>(t + teb::Peb) = process().peb;
    *gp<u32>(t + teb::CurrentLocale) = g_config.lcid;
    *gp<u64>(t + teb::ActivationContextStackPointer) = t + teb::ActivationStack;
    u64 cache = t + teb::ActivationStack + 8;  // FrameListCache: an empty list
    *gp<u64>(cache) = cache;
    *gp<u64>(cache + 8) = cache;
    // GdiTebBatch.Offset: a full batch. gdi32 then calls the kernel for every operation, where
    // otherwise it would leave some in the TEB for the kernel to play back at the next call.
    *gp<u32>(t + teb::GdiTebBatch) = 0x4D8;
    // Flags: the stack lives in the TEB, so thread exit must not hand it to RtlFreeHeap.
    *gp<u32>(t + teb::ActivationStack + 0x18) = 2;
    auto* us = gp<UnicodeString>(t + teb::StaticUnicodeString);
    us->Length = 0;
    us->MaximumLength = 261 * 2;
    us->Buffer = t + teb::StaticUnicodeBuffer;
    *gp<u64>(t + teb::DeallocationStack) = sb;
    return st::SUCCESS;
}

// ---- the process --------------------------------------------------------------------------

static std::u16string quote_arg(const std::u16string& a) {
    if (!a.empty() && a.find_first_of(u" \t\"") == std::u16string::npos) return a;
    std::u16string o = u"\"";
    size_t bs = 0;
    for (char16_t c : a) {
        if (c == u'\\') {
            ++bs;
            continue;
        }
        if (c == u'"') o.append(bs * 2 + 1, u'\\');
        else o.append(bs, u'\\');
        bs = 0;
        o += c;
    }
    o.append(bs * 2, u'\\');
    return o + u"\"";
}

// Takes the variables a key of the registry keeps, as a logon does: a path adds to the one before it.
static void registry_environment(std::vector<std::u16string>& env, const std::u16string& path) {
    auto name_of = [](const std::u16string& s) { return upcase(s.substr(0, s.find(u'='))); };
    auto find = [&](const std::u16string& name) {
        return std::find_if(env.begin(), env.end(), [&](auto& s) { return name_of(s) == upcase(name); });
    };
    RegistryLock lk;
    std::shared_ptr<RegNode> key;
    if (!nt_success(reg_open(path, false, key))) return;
    reg_load(*key);
    for (const RegValue& v : key->values) {
        std::u16string name = upcase(v.name);
        // Those are the user's own, not the system account's.
        if (name == u"USERNAME" || name == u"TEMP" || name == u"TMP" || name == u"PROCESSOR_ARCHITECTURE") continue;
        if (v.type != reg::REG_SZ && v.type != reg::REG_EXPAND_SZ) continue;
        std::u16string raw(reinterpret_cast<const char16_t*>(v.data.data()), v.data.size() / 2), text;
        raw.resize(std::min(raw.size(), raw.find(u'\0')));
        for (size_t i = 0; i < raw.size(); ++i) {
            size_t end = raw[i] == u'%' ? raw.find(u'%', i + 1) : std::u16string::npos;
            auto it = end == std::u16string::npos ? env.end() : find(raw.substr(i + 1, end - i - 1));
            if (v.type != reg::REG_EXPAND_SZ || it == env.end()) {
                text += raw[i];
                continue;
            }
            text += it->substr(it->find(u'=') + 1);
            i = end;
        }
        auto it = find(v.name);
        if (it == env.end()) env.push_back(v.name + u"=" + text);
        else if (name != u"PATH") *it = v.name + u"=" + text;
        else if (it->back() == u'=' || it->back() == u';') *it += text;
        else *it += u";" + text;
    }
}

static std::vector<std::u16string> default_environment() {
    std::string cpus = std::to_string(g_config.cpus);
    std::vector<std::string> e = {
        "ALLUSERSPROFILE=C:\\ProgramData",
        "APPDATA=C:\\Users\\user\\AppData\\Roaming",
        "CommonProgramFiles=C:\\Program Files\\Common Files",
        "CommonProgramFiles(x86)=C:\\Program Files (x86)\\Common Files",
        "CommonProgramW6432=C:\\Program Files\\Common Files",
        "COMPUTERNAME=POCKETNT",
        "ComSpec=C:\\Windows\\system32\\cmd.exe",
        "HOMEDRIVE=C:",
        "HOMEPATH=\\Users\\user",
        "LOCALAPPDATA=C:\\Users\\user\\AppData\\Local",
        "NUMBER_OF_PROCESSORS=" + cpus,
        "OS=Windows_NT",
        "Path=",
        "PATHEXT=.COM;.EXE;.BAT;.CMD",
        "PROCESSOR_ARCHITECTURE=ARM64",
        "ProgramData=C:\\ProgramData",
        "ProgramFiles=C:\\Program Files",
        "ProgramFiles(x86)=C:\\Program Files (x86)",
        "ProgramW6432=C:\\Program Files",
        "PUBLIC=C:\\Users\\Public",
        "SystemDrive=C:",
        "SystemRoot=C:\\Windows",
        "TEMP=C:\\Users\\user\\AppData\\Local\\Temp",
        "TMP=C:\\Users\\user\\AppData\\Local\\Temp",
        "USERDOMAIN=POCKETNT",
        "USERNAME=user",
        "USERPROFILE=C:\\Users\\user",
        "windir=C:\\Windows",
    };
    std::vector<std::u16string> out;
    for (auto& s : e) out.push_back(widen(s));
    registry_environment(out, u"\\REGISTRY\\MACHINE\\SYSTEM\\CurrentControlSet\\Control\\Session Manager\\Environment");
    registry_environment(out, u"\\REGISTRY\\USER\\S-1-5-21-1385281523-3014575127-2380912836-1000\\Environment");
    for (auto& s : out)
        if (s == u"Path=") s = u"Path=C:\\Windows\\system32;C:\\Windows";
    return out;
}

// RTL_USER_PROCESS_PARAMETERS offsets.
namespace upp {
constexpr u32 MaximumLength = 0x0, Length = 0x4, Flags = 0x8, ConsoleHandle = 0x10,
              StandardInput = 0x20, StandardOutput = 0x28, StandardError = 0x30, CurrentDirectory = 0x38,
              CurrentDirectoryHandle = 0x48, DllPath = 0x50, ImagePathName = 0x60, CommandLine = 0x70,
              Environment = 0x80, StartingX = 0x88, ShowWindowFlags = 0xA8, WindowTitle = 0xB0, DesktopInfo = 0xC0,
              ShellInfo = 0xD0, RuntimeData = 0xE0, EnvironmentSize = 0x3F0, Size = 0x448;
}

// PEB offsets.
namespace peb {
constexpr u32 Mutant = 0x8, ImageBaseAddress = 0x10, ProcessParameters = 0x20, ApiSetMap = 0x68,
              AnsiCodePageData = 0xA0, OemCodePageData = 0xA8, UnicodeCaseTableData = 0xB0,
              NumberOfProcessors = 0xB8, CriticalSectionTimeout = 0xC0, HeapSegmentReserve = 0xC8,
              HeapSegmentCommit = 0xD0, HeapDeCommitTotalFreeThreshold = 0xD8,
              HeapDeCommitFreeBlockThreshold = 0xE0, MaximumNumberOfHeaps = 0xEC, ProcessHeaps = 0xF0,
              OSMajorVersion = 0x118, OSMinorVersion = 0x11C, OSBuildNumber = 0x120, OSPlatformId = 0x124,
              ImageSubsystem = 0x128, ImageSubsystemMajorVersion = 0x12C, ImageSubsystemMinorVersion = 0x130,
              ActiveProcessAffinityMask = 0x138, SessionId = 0x2C0, ActivationContextData = 0x2F8;
constexpr u32 kHeapsArray = 0x800;
}

std::u16string command_line(const std::vector<std::u16string>& argv) {
    std::u16string line;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i) line += u' ';
        line += quote_arg(argv[i]);
    }
    return line;
}

// The process's handles: a child takes over the ones its parent passed, at the same values.
static void install_inherited(const BootSpec& spec) {
    std::vector<int> fds;
    for (auto& h : spec.handles)
        if (h.fd >= 0) {
            if (fds.size() <= static_cast<size_t>(h.fd)) fds.resize(static_cast<size_t>(h.fd) + 1, -1);
            fds[static_cast<size_t>(h.fd)] = kChildFirstInheritedFd + h.fd;
        }
    for (auto& h : spec.handles) {
        auto o = ke::decode_object(h, fds);
        if (!o || !handles().insert_at(h.value, o, h.access, h.attributes))
            PN_INFO("[boot] inherited handle %llx is taken or gone", (unsigned long long)h.value);
    }
}

[[noreturn]] void boot(const BootSpec& spec) {
    auto& as = AddressSpace::get();
    auto& proc = process();
    proc.pid = static_cast<u64>(getpid()) * 8;
    if (spec.child) set_process_token(spec.token);
    ke::attach(spec.parent_pid);

    setup_kusd();

    // ntdll first: it tells us the system call numbers of this Windows build.
    NTSTATUS s;
    auto ntdll = open_image_section(u"\\??\\C:\\Windows\\System32\\ntdll.dll", s);
    if (!ntdll) fatal("cannot open ntdll.dll under %s (0x%x)", fs_root().c_str(), s);
    u64 nb = 0;
    s = map_image(ntdll, nb);
    if (!nt_success(s)) fatal("cannot map ntdll.dll (0x%x)", s);
    g_ntdll.base = nb;
    g_ntdll.LdrInitializeThunk = pe_export(nb, "LdrInitializeThunk");
    g_ntdll.RtlUserThreadStart = pe_export(nb, "RtlUserThreadStart");
    g_ntdll.KiUserExceptionDispatcher = pe_export(nb, "KiUserExceptionDispatcher");
    g_ntdll.KiUserApcDispatcher = pe_export(nb, "KiUserApcDispatcher");
    g_ntdll.KiUserCallbackDispatcher = pe_export(nb, "KiUserCallbackDispatcher");
    g_ntdll.LdrSystemDllInitBlock = pe_export(nb, "LdrSystemDllInitBlock");
    if (!g_ntdll.LdrInitializeThunk || !g_ntdll.RtlUserThreadStart) fatal("ntdll.dll lacks its entry points");
    bind_syscalls(nb, "ntdll.dll");
    // The folders of the user's profile. Programs expect the shell to have made them.
    for (const char* d : {"Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos", "Favorites", "Links",
                          "Saved Games", "Searches", "Contacts", "AppData/Local/Temp", "AppData/LocalLow",
                          "AppData/Roaming/Microsoft/Windows/Recent", "AppData/Roaming/Microsoft/Windows/SendTo",
                          "AppData/Roaming/Microsoft/Windows/Start Menu/Programs", "AppData/Local/Microsoft/Windows/INetCache"}) {
        std::error_code ec;
        std::filesystem::create_directories(fs_root() + "/Users/user/" + d, ec);
    }
    registry_init(fs_root(), u"S-1-5-21-1385281523-3014575127-2380912836-1000");
    if (const u32 build = installed_build()) {
        g_config.build = build;
        *reinterpret_cast<u32*>(g_kusd_rw + kusd::NtBuildNumber) = build;
    }
    csr_init();
    timezone_init();
    update_timezone();

    // The program.
    std::u16string image_dos = spec.image;
    auto exe = open_image_section(dos_to_nt(image_dos), s);
    if (!exe) fatal("cannot open %s (0x%x)", narrow(image_dos).c_str(), s);
    if (!exe->img.runs()) fatal("%s is not an ARM64 program", narrow(image_dos).c_str());
    u64 eb = 0;
    s = map_image(exe, eb);
    if (!nt_success(s)) fatal("cannot map %s (0x%x)", narrow(image_dos).c_str(), s);
    proc.image_base = eb;
    proc.image_path = dos_to_nt(image_dos);
    prepare_accounts(proc.image_path);

    // PEB.
    u64 p = alloc_guest(0x1000);
    proc.peb = p;
    *gp<u64>(p + peb::Mutant) = ~0ull;
    *gp<u64>(p + peb::ImageBaseAddress) = eb;
    *gp<u32>(p + peb::NumberOfProcessors) = g_config.cpus;
    // Debugging aid: POCKETNT_GFLAGS sets NtGlobalFlag (0x70 = heap tail, free and parameter checks).
    if (const char* gf = std::getenv("POCKETNT_GFLAGS")) *gp<u32>(p + 0xBC) = static_cast<u32>(std::strtoul(gf, nullptr, 0));
    *gp<int64_t>(p + peb::CriticalSectionTimeout) = -2592000ll * 10000000ll;
    *gp<u64>(p + peb::HeapSegmentReserve) = 0x100000;
    *gp<u64>(p + peb::HeapSegmentCommit) = 0x2000;
    *gp<u64>(p + peb::HeapDeCommitTotalFreeThreshold) = 0x10000;
    *gp<u64>(p + peb::HeapDeCommitFreeBlockThreshold) = 0x1000;
    *gp<u32>(p + peb::MaximumNumberOfHeaps) = (0x1000 - peb::kHeapsArray) / 8;
    *gp<u64>(p + peb::ProcessHeaps) = p + peb::kHeapsArray;
    *gp<u32>(p + peb::OSMajorVersion) = 10;
    *gp<u32>(p + peb::OSMinorVersion) = 0;
    *gp<u16>(p + peb::OSBuildNumber) = static_cast<u16>(g_config.build);
    *gp<u32>(p + peb::OSPlatformId) = 2;
    *gp<u32>(p + peb::ImageSubsystem) = exe->img.subsystem;
    *gp<u32>(p + peb::ImageSubsystemMajorVersion) = exe->img.subsystem_major;
    *gp<u32>(p + peb::ImageSubsystemMinorVersion) = exe->img.subsystem_minor;
    *gp<u64>(p + peb::ActiveProcessAffinityMask) = g_config.cpus >= 64 ? ~0ull : (1ull << g_config.cpus) - 1;
    *gp<u32>(p + peb::SessionId) = 1;

    // API set schema: the .apiset section of apisetschema.dll.
    auto apiset = pe_section_bytes(system32_file("apisetschema.dll"), ".apiset");
    if (apiset.empty()) fatal("cannot read the API set schema");
    u64 am = alloc_guest(apiset.size());
    std::memcpy(gp<void>(am), apiset.data(), apiset.size());
    {
        u64 b = am, sz = apiset.size();
        u32 old;
        as.protect(b, sz, PAGE_READONLY, old);
    }
    *gp<u64>(p + peb::ApiSetMap) = am;

    auto actctx = default_activation_context(exe->nt_path, eb);
    u64 ac = alloc_guest(actctx.size());
    std::memcpy(gp<void>(ac), actctx.data(), actctx.size());
    *gp<u64>(p + peb::ActivationContextData) = ac;

    // Code page tables.
    char acp[32], oem[32];
    std::snprintf(acp, sizeof(acp), "C_%u.NLS", g_config.acp);
    std::snprintf(oem, sizeof(oem), "C_%u.NLS", g_config.oemcp);
    u64 acp_data = load_file_readonly(system32_file(acp));
    u64 oem_data = g_config.oemcp == g_config.acp ? acp_data : load_file_readonly(system32_file(oem));
    u64 case_data = load_file_readonly(system32_file("l_intl.nls"));
    if (!acp_data || !oem_data || !case_data) fatal("missing code page tables (%s, %s, l_intl.nls)", acp, oem);
    *gp<u64>(p + peb::AnsiCodePageData) = acp_data;
    *gp<u64>(p + peb::OemCodePageData) = oem_data;
    *gp<u64>(p + peb::UnicodeCaseTableData) = case_data;

    // A console program without a terminal still has a console, and so do the programs it starts.
    if (!console_enabled() && !spec.console_windows && (spec.child || exe->img.subsystem == 3)) {
        ConsoleState cs = spec.child ? spec.console_state() : ConsoleState{};
        console_init_hidden(spec.child ? &cs : nullptr);
    }
    // Standard handles: the host's stdin, stdout and stderr.
    auto dev_of = [](int fd) {
        struct stat sb;
        if (fstat(fd, &sb) == 0 && S_ISREG(sb.st_mode)) return Device::Disk;
        return Device::Pipe;
    };
    // A terminal becomes a Windows console: the process gets a console reference and console handles.
    auto std_file = [&](int fd) {
        if (console_enabled() && (isatty(fd) || console_forced())) {
            auto f = console_file(fd == 0 ? ConKind::Input : ConKind::Output);
            f->fd = fd;
            return f;
        }
        return make_fd_file(fd, false, dev_of(fd));
    };
    u64 hin, hout, herr, hcon;
    if (spec.child) {
        install_inherited(spec);
        hin = spec.std_in;
        hout = spec.std_out;
        herr = spec.std_err;
        hcon = spec.console;
        PN_INFO("[boot] child: console %llx, std %llx %llx %llx, %zu handles", (unsigned long long)hcon,
                (unsigned long long)hin, (unsigned long long)hout, (unsigned long long)herr, spec.handles.size());
        // No console (0) or a new one (-2, or -3 without a window): it gets the one terminal we
        // have; without a terminal the process runs detached (-1) on its std handles.
        // Where consoles are windows, kernelbase makes one itself (nt/condrv.cpp).
        g_config.console_windows = spec.console_windows;
        if ((hcon == 0 || hcon == ~0ull - 1 || hcon == ~0ull - 2) && (console_enabled() || !g_config.console_windows))
            hcon = console_enabled() ? handles().insert(console_file(ConKind::Reference), 0x12019F) : ~0ull;
    } else {
        hin = handles().insert(std_file(0), 0x12019F);
        hout = handles().insert(std_file(1), 0x12019F);
        herr = handles().insert(std_file(2), 0x12019F);
        // A program with windows, started without a terminal: the console programs it starts get windows too.
        g_config.console_windows = !console_enabled() && exe->img.subsystem == 2;
        hcon = console_enabled() ? handles().insert(console_file(ConKind::Reference), 0x12019F) : g_config.console_windows ? 0 : ~0ull;
    }

    // Current directory.
    std::u16string cwd = spec.cwd.empty() ? g_config.cwd : spec.cwd;
    if (cwd.empty() || cwd.back() != u'\\') cwd += u'\\';
    u64 hcwd = 0;
    {
        ResolvedPath rp;
        if (nt_success(resolve_nt_path(dos_to_nt(cwd), rp)) && rp.exists) {
            int fd = ::open(rp.host.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
            if (fd >= 0) {
                auto f = make_fd_file(fd, true, Device::Disk);
                f->directory = true;
                f->host_path = rp.host;
                f->nt_path = dos_to_nt(cwd);
                f->options = FILE_SYNCHRONOUS_IO_NONALERT | FILE_DIRECTORY_FILE;
                hcwd = handles().insert(f, 0x100020);
            }
        }
    }

    // Process parameters, normalized: every pointer is absolute.
    const std::u16string& cmdline = spec.cmdline;
    // The environment: a child's block as its parent gave it, else ours, sorted as Windows keeps it.
    std::vector<std::u16string> env;
    if (!spec.environment.empty()) {
        for (size_t i = 0; i < spec.environment.size() && spec.environment[i];) {
            size_t e = spec.environment.find(u'\0', i);
            if (e == std::u16string::npos) e = spec.environment.size();
            env.push_back(spec.environment.substr(i, e - i));
            i = e + 1;
        }
    } else {
        env = default_environment();
        std::sort(env.begin(), env.end(), [](const std::u16string& a, const std::u16string& b) { return upcase(a) < upcase(b); });
    }
    size_t env_chars = 1;
    for (auto& e : env) env_chars += e.size() + 1;

    u64 pp = alloc_guest(0x10000 + env_chars * 2 + cmdline.size() * 2 + spec.runtime_data.size() + spec.title.size() * 2 +
                         spec.dll_path.size() * 2 + spec.desktop.size() * 2 + spec.shell_info.size() * 2);
    u64 pool = pp + align_up(upp::Size, 16);
    *gp<u32>(pp + upp::MaximumLength) = upp::Size;
    *gp<u32>(pp + upp::Length) = upp::Size;
    *gp<u32>(pp + upp::Flags) = 0x1;  // RTL_USER_PROC_PARAMS_NORMALIZED
    // Without a terminal: CONSOLE_DETACHED_PROCESS, the std handles are files or pipes.
    *gp<u64>(pp + upp::ConsoleHandle) = hcon;
    *gp<u64>(pp + upp::StandardInput) = hin;
    *gp<u64>(pp + upp::StandardOutput) = hout;
    *gp<u64>(pp + upp::StandardError) = herr;
    put_ustr(pp + upp::CurrentDirectory, pool, cwd);
    gp<UnicodeString>(pp + upp::CurrentDirectory)->MaximumLength = 520;
    pool += 520;
    *gp<u64>(pp + upp::CurrentDirectoryHandle) = hcwd;
    put_ustr(pp + upp::DllPath, pool, spec.dll_path);
    put_ustr(pp + upp::ImagePathName, pool, image_dos);
    put_ustr(pp + upp::CommandLine, pool, cmdline);
    put_ustr(pp + upp::WindowTitle, pool, spec.title.empty() ? image_dos : spec.title);
    put_ustr(pp + upp::DesktopInfo, pool, spec.desktop.empty() ? u"WinSta0\\Default" : spec.desktop);
    put_ustr(pp + upp::ShellInfo, pool, spec.shell_info);
    {  // RuntimeData is bytes: the C runtime's table of inherited descriptors
        auto* us = gp<UnicodeString>(pp + upp::RuntimeData);
        us->Length = us->MaximumLength = static_cast<u16>(spec.runtime_data.size());
        us->Buffer = spec.runtime_data.empty() ? 0 : pool;
        std::memcpy(gp<void>(pool), spec.runtime_data.data(), spec.runtime_data.size());
        pool += align_up(spec.runtime_data.size(), 8);
    }
    if (spec.window.size() == upp::ShowWindowFlags + 4 - upp::StartingX)
        std::memcpy(gp<void>(pp + upp::StartingX), spec.window.data(), spec.window.size());
    else
        *gp<u32>(pp + upp::ShowWindowFlags) = 1;  // SW_SHOWNORMAL
    pool = align_up(pool, 16);
    // The block's length covers the structure and its strings; ntdll copies exactly that.
    *gp<u32>(pp + upp::MaximumLength) = static_cast<u32>(pool - pp);
    *gp<u32>(pp + upp::Length) = static_cast<u32>(pool - pp);
    u64 envp = pool;
    for (auto& e : env) {
        std::memcpy(gp<void>(pool), e.data(), e.size() * 2);
        pool += e.size() * 2;
        *gp<char16_t>(pool) = 0;
        pool += 2;
    }
    *gp<char16_t>(pool) = 0;
    *gp<u64>(pp + upp::Environment) = envp;
    *gp<u64>(pp + upp::EnvironmentSize) = env_chars * 2;
    *gp<u64>(p + peb::ProcessParameters) = pp;

    // The initial thread.
    auto th = std::make_shared<Thread>();
    th->tid = static_cast<u64>(gettid()) * 8 + 4;
    s = setup_thread_memory(th.get(), std::max<u64>(exe->img.stack_reserve, 1 << 20), exe->img.stack_commit);
    if (!nt_success(s)) fatal("cannot allocate the initial thread");
    *gp<u16>(th->teb + teb::SameTebFlags) = 0x400;  // InitialThread: ntdll gives .NET programs their entry point by it
    handles().insert(th, 0x1FFFFF);  // keeps it alive; Windows code never sees this handle
    register_thread(th);

    Context ctx{};
    ctx.ContextFlags = CONTEXT_FULL;
    ctx.Pc = g_ntdll.RtlUserThreadStart;
    debug_image_mapped(narrow(exe->nt_path), eb);
    debug_image_mapped("ntdll.dll", nb);
    ctx.X[0] = eb + exe->img.entry_rva;
    ctx.X[1] = p;
    ctx.X[18] = th->teb;
    ctx.Sp = th->stack_base;
    PN_INFO("[boot] %s at %llx, ntdll at %llx, PEB %llx, TEB %llx", narrow(image_dos).c_str(), (unsigned long long)eb,
            (unsigned long long)nb, (unsigned long long)p, (unsigned long long)th->teb);
    // A child tells its parent where things are, then waits for NtResumeThread.
    proc.main_tid = th->tid;
    proc.params = pp;
    proc.command_line = cmdline;
    proc.image = image_information(exe->img);
    proc.image.TransferAddress = eb + exe->img.entry_rva;
    ensure_namespace();
    ke::start();
    if (spec.child) {
        child_report_ready(p, pp, th->tid);
        child_wait_resume();
    }
    run_initial_thread(th.get(), ctx);
}

}  // namespace pn
