// The graphics kernel's calls (D3DKMT* in gdi32, as the Windows driver kit's d3dkmthk.h has them).
// There is always the software adapter Windows calls the Microsoft Basic Render Driver: its
// user-mode half, d3d10warp.dll, draws with the CPU, so what is left for the kernel is
// bookkeeping of memory and synchronization. The phone's GPU is a second one (gpu.cpp).
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "../boot.hpp"
#include "../fs.hpp"
#include "../log.hpp"
#include "../spawn.hpp"
#include "../syscall.hpp"
#include "../vm.hpp"
#include "dcomp.hpp"
#include "dxgk.hpp"
#include "gpu.hpp"
#include "draw.hpp"
#include "internal.hpp"
#include "win32k.hpp"
#include "window.hpp"

namespace pn::win32k {

namespace {

// What a context gets to write its commands to: bytes, allocations (8 bytes each), patches (24).
constexpr u32 kCommands = 0x10000, kAllocations = 0x1000, kPatches = 0x1000;
constexpr u32 kBuffers = kCommands + kAllocations * 8 + kPatches * 24;

// The software adapter, and the phone's GPU, whose user-mode half is driver/umd (pntd3d.dll).
constexpr u32 kAdapter = 0x40000040, kGpu = ::gpu::kGpuAdapter;
constexpr u32 kLuidLow = 0x9A5E, kGpuLuidLow = 0x9A5F, kLuidHigh = 0;

// D3DKMT_ADAPTERINFO {hAdapter, LUID, NumOfSources, bPrecisePresentRegionsPreferred}
// The one that shows has the display: the software adapter where it is alone.
constexpr u32 kAdapterInfo[2][5] = {{kGpu, kGpuLuidLow, kLuidHigh, 1, 0}, {kAdapter, kLuidLow, kLuidHigh, 0, 0}}, kAlone[5] = {kAdapter, kLuidLow, kLuidHigh, 1, 0};

std::u16string_view adapter_name(bool gpu) {
    if (!gpu) return u"Microsoft Basic Render Driver";
    static const std::u16string name = [] {
        const char* env = std::getenv("POCKETNT_GPU_NAME");
        if (!env || !*env) return std::u16string(u"PocketNT Graphics (Vulkan)");
        std::u16string out;
        for (const unsigned char* s = reinterpret_cast<const unsigned char*>(env); *s && out.size() < 120; ++s)
            out.push_back(*s < 0x80 ? static_cast<char16_t>(*s) : u'?');
        return out.empty() ? std::u16string(u"PocketNT Graphics (Vulkan)") : out;
    }();
    return name;
}

void adapter_ids(bool gpu, u32& vendor, u32& device) {
    if (!gpu) {
        vendor = 0x1414;
        device = 0x8C;
        return;
    }
    static const std::pair<u32, u32> ids = [] {
        auto parse_hex = [](const char* name, u32 fallback) -> u32 {
            const char* env = std::getenv(name);
            if (!env || !*env) return fallback;
            char* end = nullptr;
            unsigned long v = std::strtoul(env, &end, 16);
            return (end && end != env && v <= 0xFFFFFFFFul && v != 0) ? static_cast<u32>(v) : fallback;
        };
        return std::pair<u32, u32>{parse_hex("POCKETNT_GPU_VENDOR", 0x1010), parse_hex("POCKETNT_GPU_DEVICE", 0x4E54)};
    }();
    vendor = ids.first;
    device = ids.second;
}

u64 shared_memory_budget() {
    static const u64 budget = [] {
        long pages = sysconf(_SC_PHYS_PAGES);
        long page_size = sysconf(_SC_PAGESIZE);
        if (pages <= 0 || page_size <= 0) return u64(2ull << 30);
        return static_cast<u64>(pages) * static_cast<u64>(page_size) / 2;
    }();
    return budget;
}

bool have_gpu() {
    static const bool yes = [] {
        const char* v = std::getenv("POCKETNT_GPU");  // 0: do without it
        if (v && *v == '0') {
            PN_INFO("[dxgk] GPU disabled via POCKETNT_GPU=0 (using WARP)");
            return false;
        }
        if (!gpu_available()) {
            PN_INFO("[dxgk] GPU disabled: pntgpu/libpntgpu.so not found or not executable");
            return false;
        }
        ResolvedPath rp;
        if (!nt_success(resolve_nt_path(u"\\??\\C:\\Windows\\System32\\pntd3d.dll", rp)) || !rp.exists) {
            PN_INFO("[dxgk] GPU disabled: C:\\Windows\\System32\\pntd3d.dll is missing");
            return false;
        }
        u32 vendor = 0, device = 0;
        adapter_ids(true, vendor, device);
        PN_INFO("[dxgk] GPU enabled: %s (%04x:%04x)", narrow(std::u16string(adapter_name(true))).c_str(), vendor, device);
        return true;
    }();
    return yes;
}
// The adapter the display is on.
u32 display_luid() { return have_gpu() ? kGpuLuidLow : kLuidLow; }
bool is_adapter(u32 h) { return h == kAdapter || (h == kGpu && have_gpu()); }
bool is_luid(const u32* luid) { return luid[1] == kLuidHigh && (luid[0] == kLuidLow || (luid[0] == kGpuLuidLow && have_gpu())); }
constexpr u32 kTarget = 0x100;  // the display's number
// The display shows 60 pictures a second, by the clock: there is no other sign of the real one here.
constexpr u64 kPicture = 1'000'000'000 / 60;
u32 blank_lines(u32 height) { return height / 24 + 1; }
u64 display_clock() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return u64(t.tv_sec) * 1'000'000'000 + u64(t.tv_nsec);
}

void put(u64 at, std::u16string_view v, size_t max_chars = 259) {
    size_t n = std::min(v.size(), max_chars);
    std::memcpy(gp<void>(at), v.data(), n * 2);
    *gp<u16>(at + n * 2) = 0;
}

NTSTATUS list_adapters(u64 count_at, u64 list) {
    u32& n = *gp<u32>(count_at);
    u32 all = have_gpu() ? 2 : 1;
    if (list) {
        if (n < all) return st::BUFFER_TOO_SMALL;
        std::memcpy(gp<void>(list), all == 1 ? kAlone : kAdapterInfo[0], all * sizeof kAlone);
    }
    n = all;
    return st::SUCCESS;
}

}  // namespace

namespace dxgk {
Object::~Object() {
    u64 whole = 0;
    if (owned) AddressSpace::get().free(memory, whole, MEM_RELEASE);
}
std::mutex g_mu;
std::condition_variable g_work_done;
static std::unordered_map<u32, std::shared_ptr<Object>> g_objects;
static u32 g_next = 0x80000000;

u32 add(std::shared_ptr<Object> o) {
    std::lock_guard lk(g_mu);
    g_next += 0x40;
    g_objects[g_next] = std::move(o);
    return g_next;
}
std::shared_ptr<Object> find(u32 h, Object::Type type) {
    std::lock_guard lk(g_mu);
    auto it = g_objects.find(h);
    return it != g_objects.end() && it->second->type == type ? it->second : nullptr;
}
bool drop(u32 h) {
    std::lock_guard lk(g_mu);
    return g_objects.erase(h) != 0;
}

}  // namespace dxgk
using namespace dxgk;

// D3DKMT_ENUMADAPTERS3 {Filter:64, NumAdapters:32, pAdapters}
NTSYS(NtDxgkEnumAdapters3) {
    if (!c.arg(0)) return st::INVALID_PARAMETER;
    return list_adapters(c.arg(0) + 8, *gp<u64>(c.arg(0) + 0x10));
}
// D3DKMT_ENUMADAPTERS2 {NumAdapters:32, pAdapters}
NTSYS(NtGdiDdDDIEnumAdapters2) {
    if (!c.arg(0)) return st::INVALID_PARAMETER;
    return list_adapters(c.arg(0), *gp<u64>(c.arg(0) + 8));
}
// D3DKMT_ENUMADAPTERS {NumAdapters:32, Adapters[16]}
NTSYS(NtGdiDdDDIEnumAdapters) {
    if (!c.arg(0)) return st::INVALID_PARAMETER;
    *gp<u32>(c.arg(0)) = 16;
    return list_adapters(c.arg(0), c.arg(0) + 4);
}
// D3DKMT_OPENADAPTERFROMLUID {LUID, hAdapter out}
NTSYS(NtGdiDdDDIOpenAdapterFromLuid) {
    u64 p = c.arg(0);
    if (!p || !is_luid(gp<u32>(p))) return st::INVALID_PARAMETER;
    *gp<u32>(p + 8) = *gp<u32>(p) == kGpuLuidLow ? kGpu : kAdapter;
    return st::SUCCESS;
}
// D3DKMT_OPENADAPTERFROMHDC {hDc, hAdapter@8 out, LUID@0xC out, source@0x14 out}. Direct3D 9 finds its adapter
// this way. It gets WARP, which has Direct3D 9's driver interface too: the GPU's driver is for 10 and 11.
NTSYS(NtGdiDdDDIOpenAdapterFromHdc) {
    u64 p = c.arg(0);
    if (!p) return st::INVALID_PARAMETER;
    *gp<u32>(p + 8) = kAdapter;
    gp<u32>(p + 0xC)[0] = kLuidLow;
    gp<u32>(p + 0xC)[1] = 0;
    *gp<u32>(p + 0x14) = 0;
    return st::SUCCESS;
}
NTSYS(NtGdiDdDDICloseAdapter) { return st::SUCCESS; }

// D3DKMT_QUERYADAPTERINFO {hAdapter, type, data, size:32}
NTSYS(NtGdiDdDDIQueryAdapterInfo) {
    u64 p = c.arg(0);
    if (!p || !is_adapter(*gp<u32>(p))) return st::INVALID_PARAMETER;
    bool gpu = *gp<u32>(p) == kGpu;
    u32 type = *gp<u32>(p + 4), size = *gp<u32>(p + 0x10);
    u64 data = *gp<u64>(p + 8);
    PN_TRACE("    adapter info %u, %u bytes", type, size);
    if (!data) return st::INVALID_PARAMETER;
    auto number = [&](u32 v) -> NTSTATUS {
        if (size < 4) return st::BUFFER_TOO_SMALL;
        std::memset(gp<void>(data), 0, size);
        *gp<u32>(data) = v;
        return st::SUCCESS;
    };
    switch (type) {
    case 0:  // UMDRIVERPRIVATE: what d3d10warp.dll wants to know of its kernel half {?, driver model,
             // flags}. Flags 8 and 0x10: it does without that half, and does not ask it
             // for its limits, so few private requests come here.
        if (size < 12) return st::BUFFER_TOO_SMALL;
        gp<u32>(data)[0] = 0;
        gp<u32>(data)[1] = 0x2000;
        gp<u32>(data)[2] = 0x1C;
        return st::SUCCESS;
    case 1:  // UMDRIVERNAME {version, name[260]}
        if (size < 0x20C) return st::BUFFER_TOO_SMALL;
        if (gpu && *gp<u32>(data) > 2) return 0xC000000F;  // for Direct3D 10 and 11 only. STATUS_NO_SUCH_FILE
        put(data + 4, gpu ? u"C:\\Windows\\System32\\pntd3d.dll" : u"C:\\Windows\\System32\\d3d10warp.dll", 259);
        return st::SUCCESS;
    case 3:  // GETSEGMENTSIZE {dedicated video, dedicated system, shared}
        if (size < 0x18) return st::BUFFER_TOO_SMALL;
        gp<u64>(data)[0] = gp<u64>(data)[1] = 0;
        gp<u64>(data)[2] = shared_memory_budget();
        return st::SUCCESS;
    case 5:  // FLIPQUEUEINFO {frames in the hardware, in software, flags}
        if (size < 12) return st::BUFFER_TOO_SMALL;
        gp<u32>(data)[0] = 1;
        gp<u32>(data)[1] = 3;
        gp<u32>(data)[2] = 0;
        return st::SUCCESS;
    case 6: case 53:  // ADAPTERADDRESS(_RENDER) {bus, device, function}
        if (size < 12) return st::BUFFER_TOO_SMALL;
        gp<u32>(data)[0] = 0;
        gp<u32>(data)[1] = gpu ? 1 : 0;
        gp<u32>(data)[2] = 0;
        return st::SUCCESS;
    case 8: case 54:  // ADAPTERREGISTRYINFO {adapter, bios, dac, chip: [260]}
        if (size < 0x820) return st::BUFFER_TOO_SMALL;
        std::memset(gp<void>(data), 0, 0x820);
        put(data, adapter_name(gpu), 259);
        return st::SUCCESS;
    case 11: case 55: return number(0);     // CHECKDRIVERUPDATESTATUS: no driver is being replaced
    case 13: case 56: return number(gpu ? 1105 : 2000);  // DRIVERVERSION: WDDM 1.1 goes with Direct3D 11.0's driver interface, 2.0 with WARP's
    case 15: case 57: return number(gpu ? 0x3 : 0x5);   // ADAPTERTYPE: renders, and shows or is software
    case 17:  // WDDM_1_2_CAPS {preemption of graphics and of compute, flags: 0x20 software bitmaps}
        if (size < 12) return st::BUFFER_TOO_SMALL;
        gp<u32>(data)[0] = gp<u32>(data)[1] = 0;
        gp<u32>(data)[2] = 0x20;
        return st::SUCCESS;
    case 18:  // UMD_DRIVER_VERSION: as a file version
        if (size < 8) return st::BUFFER_TOO_SMALL;
        *gp<u64>(data) = 10ull << 48 | u64(g_config.build) << 16 | 1;
        return st::SUCCESS;
    case 25: {  // NODEMETADATA {NodeOrdinalAndAdapterIndex (in), EngineType, FriendlyName[32], Flags, Reserved, GpuMmuSupported, IoMmuSupported}
        if (size < 0x48) return st::BUFFER_TOO_SMALL;
        u32 idx = *gp<u32>(data);
        if ((idx & 0xFFFF) != 0 || (idx >> 16) != 0) return st::INVALID_PARAMETER;
        std::memset(gp<void>(data + 4), 0, size - 4);
        *gp<u32>(data + 4) = 1;  // DXGK_ENGINE_TYPE_3D
        put(data + 8, u"3D", 31);
        return st::SUCCESS;
    }
    case 48:  // QUERYREGISTRY {.., status@0x21c}: 2 = no such value
        if (size < 0x228) return st::BUFFER_TOO_SMALL;
        *gp<u32>(data + 0x218) = 0;
        *gp<u32>(data + 0x21C) = 2;
        return st::SUCCESS;
    case 60:  // ADAPTER_UNIQUE_GUID, as text
        if (size < 0x50) return st::BUFFER_TOO_SMALL;
        put(data, gpu ? u"{504E5400-0001-4000-8000-000000000002}" : u"{504E5400-0001-4000-8000-000000000001}", 39);
        return st::SUCCESS;
    case 61: case 62:  // NODEPERFDATA, ADAPTERPERFDATA: no clocks or temperatures to tell
        std::memset(gp<void>(data), 0, size);
        return st::SUCCESS;
    case 63:  // ADAPTERPERFDATA_CAPS {PhysicalAdapterIndex (in), ...}
        if (size < 4) return st::BUFFER_TOO_SMALL;
        std::memset(gp<void>(data + 4), 0, size - 4);
        return st::SUCCESS;
    case 64:  // GPUVERSION {PhysicalAdapterIndex (in), BiosVersion[32], GpuArchitecture[32]}
        if (size < 0x84) return st::BUFFER_TOO_SMALL;
        std::memset(gp<void>(data + 4), 0, size - 4);
        put(data + 0x44, adapter_name(gpu), 31);
        return st::SUCCESS;
    case 65: case 66:  // DRIVER_DESCRIPTION
        if (size < 0x2000) return st::BUFFER_TOO_SMALL;
        put(data, adapter_name(gpu), 259);
        return st::SUCCESS;
    // What later driver models can do besides, overlays and flips: none of it.
    case 19: case 20: case 22: case 23: case 27: case 28: case 38: case 39: case 40: case 43: case 44: case 45: case 46:
    case 58: case 59: case 68: case 70: case 71: case 72: case 73: case 74: case 75: case 76: case 77: case 80: case 81:
        std::memset(gp<void>(data), 0, size);
        return st::SUCCESS;
    case 24: return number(4);              // how the GPU addresses memory: each process has its own addresses
    case 30: return number(1);              // PHYSICALADAPTERCOUNT
    case 31: {                              // PHYSICALADAPTERDEVICEIDS {index, vendor, device, ...}
        if (size < 0x1C) return st::BUFFER_TOO_SMALL;
        std::memset(gp<void>(data + 4), 0, 0x18);
        u32 vendor = 0, device = 0;
        adapter_ids(gpu, vendor, device);
        gp<u32>(data)[1] = vendor;
        gp<u32>(data)[2] = device;
        return st::SUCCESS;
    }
    }
    PN_INFO("[dxgk] adapter info %u (%u bytes) is not known", type, size);
    return st::INVALID_PARAMETER;
}

// --- the display configuration (wingdi.h, DISPLAYCONFIG_*): one path, from the adapter's source 0
// to its target 0 ---

// NtUserGetDisplayConfigBufferSizes(flags, paths*, modes*, ..)
NTSYS(NtUserGetDisplayConfigBufferSizes) {
    if (!c.arg(1) || !c.arg(2)) return st::INVALID_PARAMETER;
    *gp<u32>(c.arg(1)) = 1;
    *gp<u32>(c.arg(2)) = 2;
    return st::SUCCESS;
}

// NtUserQueryDisplayConfig(flags, count of paths*, paths, topology*, ..): the kernel's paths are not
// the public DISPLAYCONFIG_PATH_INFO but bigger, and hold the modes too; user32 takes them apart. What is
// in them was seen from outside: in the answers of a Windows with two displays, and by returning different
// values here and calling the public QueryDisplayConfig, to see where each comes out. A wrong answer makes user32 write past the caller's arrays, so 26H2,
// where nobody has looked yet, gets none.
NTSYS(NtUserQueryDisplayConfig) {
    if (g_config.build >= 26300) return st::NOT_SUPPORTED;
    if (!c.arg(1) || !c.arg(2)) return st::INVALID_PARAMETER;
    u32& n = *gp<u32>(c.arg(1));
    if (n < 1) return st::BUFFER_TOO_SMALL;
    n = 1;
    const u32 w = u32(screen()->width), h = u32(screen()->height), all_w = w + 160, all_h = h + blank_lines(h), rate = all_w * all_h * 60;
    struct Path {
        u32 valid[2], unknown0[2], luid[2], source, target;
        u32 pixel_rate[2], lines[2], pictures[2], active[2], total[2], standard, order;  // DISPLAYCONFIG_VIDEO_SIGNAL_INFO
        u32 technology, unknown1, width, height, format, unknown2, rotation, scaling, unknown3, x, y;
        u32 path_w, path_h, unknown4[2], left, top, right, bottom, unknown5[6], unknown6, unknown7[8];
    } q{};
    static_assert(sizeof q == 0xD8);
    q.valid[0] = 0x820B8F, q.valid[1] = 0xE10DF400;  // which of these are there, that it is connected and in use
    q.luid[0] = display_luid(), q.luid[1] = kLuidHigh;
    q.target = kTarget;
    q.pixel_rate[0] = rate;
    q.lines[0] = rate, q.lines[1] = all_w;
    q.pictures[0] = 60, q.pictures[1] = 1;
    q.active[0] = w, q.active[1] = h, q.total[0] = all_w, q.total[1] = all_h;
    q.standard = 255, q.order = 1;  // none, progressive
    q.technology = 0x80000000;      // built in
    q.unknown1 = 5;
    q.width = w, q.height = h, q.format = 21;  // A8R8G8B8
    q.unknown2 = 0x300;
    q.rotation = q.scaling = 1;
    q.path_w = q.right = w, q.path_h = q.bottom = h;
    q.unknown6 = 8;
    std::memcpy(gp<void>(c.arg(2)), &q, sizeof q);
    if (c.arg(3)) *gp<u32>(c.arg(3)) = 1;  // DISPLAYCONFIG_TOPOLOGY_INTERNAL
    return st::SUCCESS;
}

// NtUserDisplayConfigGetDeviceInfo(header {type, size, LUID, id})
NTSYS(NtUserDisplayConfigGetDeviceInfo) {
    u64 p = c.arg(0);
    if (!p) return st::INVALID_PARAMETER;
    i32 type = *gp<i32>(p);
    u32 size = *gp<u32>(p + 4);
    PN_TRACE("    display info %d, %u bytes, of %x:%x, %x", type, size, gp<u32>(p + 8)[1], gp<u32>(p + 8)[0], gp<u32>(p + 8)[2]);
    if (size < 0x14) return st::INVALID_PARAMETER;
    if (type != 1 && !is_luid(gp<u32>(p + 8))) return st::INVALID_PARAMETER;
    bool gpu = *gp<u32>(p + 8) == kGpuLuidLow;
    switch (type) {
    case 1:  // GET_SOURCE_NAME
        if (size < 0x54) return st::INVALID_PARAMETER;
        put(p + 0x14, u"\\\\.\\DISPLAY1", 31);
        return st::SUCCESS;
    case 2:  // GET_TARGET_NAME {flags, technology, ids, connector, name[64], path[128]}
        if (size < 0x1A4) return st::INVALID_PARAMETER;
        std::memset(gp<void>(p + 0x14), 0, 0x1A4 - 0x14);
        *gp<u32>(p + 0x18) = 0x80000000;
        put(p + 0x24, u"PocketNT Display", 63);
        return st::SUCCESS;
    case 4:  // GET_ADAPTER_NAME
        if (size < 0x114) return st::INVALID_PARAMETER;
        put(p + 0x14, gpu ? u"\\\\?\\ROOT#PocketNT#0000" : u"\\\\?\\ROOT#BasicRender#0000", 127);
        return st::SUCCESS;
    case 9:  // GET_ADVANCED_COLOR_INFO {flags, encoding: RGB, bits a channel}
        if (size < 0x20) return st::INVALID_PARAMETER;
        gp<u32>(p + 0x14)[0] = gp<u32>(p + 0x14)[1] = 0;
        gp<u32>(p + 0x14)[2] = 8;
        return st::SUCCESS;
    case -21: {  // to DXGI: the adapter, first as the one that shows, then as the one that draws
        if (size < 0x808) return st::INVALID_PARAMETER;
        std::memset(gp<void>(p + 0x14), 0, size - 0x14);
        u32 vendor = 0, device = 0;
        adapter_ids(gpu, vendor, device);
        for (u64 at : {p + 0x14, p + 0x340}) {  // {bus, vendor, device, subsystem x 2, revision, driver model, name}
            gp<u32>(at)[1] = vendor;
            gp<u32>(at)[2] = device;
            gp<u32>(at)[6] = gpu ? 1105 : 2000;
            put(at + 0x1C, adapter_name(gpu), 127);
        }
        if (gp<u32>(p + 8)[0] == display_luid() && gp<u32>(p + 8)[2] == 0) {  // and its display, or there is no IDXGIOutput
            const u32 w = u32(screen()->width), h = u32(screen()->height);
            gp<Rect>(p + 0x66C)[0] = {0, 0, i32(w), i32(h)};
            put(p + 0x67C, u"\\\\.\\DISPLAY1");
            // {target, in use, width, height, format, pictures a second x 2, rotation, scaling, rectangle, .., bits a channel}
            const u32 shown[] = {kTarget, 1, w, h, 4, 60, 1, 1, 1, 0, 0, w, h, 0, 0, 8};
            std::memcpy(gp<void>(p + 0x77C), shown, sizeof shown);
            // Red, green, blue and white of sRGB in 1/1024; the darkest, the brightest and the brightest whole picture in 1/10000 nit.
            const u32 colours[] = {655, 338, 307, 614, 154, 61, 320, 337, 5000, 2700000, 2700000};
            std::memcpy(gp<void>(p + 0x7C0), colours, sizeof colours);
        }
        return st::SUCCESS;
    }
    }
    PN_INFO("[dxgk] display info %d (%u bytes) is not known", type, size);
    return st::INVALID_PARAMETER;
}

// D3DKMT_CREATEDEVICE {hAdapter, .., flags@8, hDevice@0xC out, ...}
NTSYS(NtGdiDdDDICreateDevice) {
    u64 p = c.arg(0);
    if (!p || !is_adapter(*gp<u32>(p))) return st::INVALID_PARAMETER;
    auto o = std::make_shared<Object>();
    o->type = Object::Device;
    *gp<u32>(p + 0xC) = add(o);
    return st::SUCCESS;
}
NTSYS(NtGdiDdDDIDestroyDevice) { return c.arg(0) && drop(*gp<u32>(c.arg(0))) ? st::SUCCESS : st::INVALID_PARAMETER; }

// D3DKMT_CREATECONTEXT {hDevice, node, engine, flags, data*, size, hint, hContext@0x20 out, ...}
NTSYS(NtGdiDdDDICreateContext) {
    u64 p = c.arg(0);
    if (!p || !find(*gp<u32>(p), Object::Device)) return st::INVALID_PARAMETER;
    auto o = std::make_shared<Object>();
    o->type = Object::Context;
    o->size = kBuffers;
    o->owned = nt_success(AddressSpace::get().allocate(o->memory, o->size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!o->owned) return st::NO_MEMORY;
    *gp<u32>(p + 0x20) = add(o);
    *gp<u64>(p + 0x28) = o->memory;  // commands, allocations, patch locations
    *gp<u32>(p + 0x30) = kCommands;
    *gp<u64>(p + 0x38) = o->memory + kCommands;
    *gp<u32>(p + 0x40) = kAllocations;
    *gp<u64>(p + 0x48) = o->memory + kCommands + kAllocations * 8;
    *gp<u32>(p + 0x50) = kPatches;
    return st::SUCCESS;
}
NTSYS(NtGdiDdDDIDestroyContext) { return c.arg(0) && drop(*gp<u32>(c.arg(0))) ? st::SUCCESS : st::INVALID_PARAMETER; }

// D3DKMT_CREATEALLOCATION {hDevice, hResource, hGlobalShare, runtime data*@0x10, size, driver data*@0x20,
// size@0x28, count@0x2C, infos*@0x30, flags@0x38}; info {hAllocation, memory*@8, data*@0x10, size@0x18, ...}
NTSYS(NtGdiDdDDICreateAllocation) {
    u64 p = c.arg(0);
    if (!p || !find(*gp<u32>(p), Object::Device)) return st::INVALID_PARAMETER;
    u32 n = *gp<u32>(p + 0x2C), flags = *gp<u32>(p + 0x38);
    u64 infos = *gp<u64>(p + 0x30);
    if (flags & ~1u) PN_INFO("[dxgk] allocation flags %x", flags);
    std::shared_ptr<Object> resource;
    if (flags & 1) {  // CreateResource
        resource = std::make_shared<Object>();
        resource->type = Object::Resource;
    } else if (u32 r = gp<u32>(p)[1]) {
        resource = find(r, Object::Resource);
        if (!resource) return st::INVALID_PARAMETER;
    }
    std::vector<u32> made;
    for (u32 i = 0; i < n; ++i) {
        u64 a = infos + u64(i) * 0x28, data = *gp<u64>(a + 0x10);
        auto o = std::make_shared<Object>();
        o->type = Object::Allocation;
        if (data && *gp<u32>(a + 0x18) >= sizeof o->what) std::memcpy(&o->what, gp<void>(data), sizeof o->what);
        o->size = o->what.size;
        o->memory = *gp<u64>(a + 8);
        PN_TRACE("    allocation kind %u %ux%u format %u pitch %u: %u bytes", o->what.kind, o->what.width, o->what.height, o->what.format,
                 o->what.pitch, o->what.size);
        if (!o->memory) {
            u64 size = o->size ? o->size : 4096;
            o->owned = nt_success(AddressSpace::get().allocate(o->memory, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!o->owned) {
                for (u32 h : made) drop(h);
                return st::NO_MEMORY;
            }
        }
        made.push_back(*gp<u32>(a) = add(o));
    }
    if (resource) resource->parts.insert(resource->parts.end(), made.begin(), made.end());
    if (flags & 1) gp<u32>(p)[1] = add(resource);
    return st::SUCCESS;
}

namespace {
// {hDevice, hResource, handles*, count}: the whole resource, or some allocations
NTSTATUS destroy_allocations(u64 p) {
    if (!p) return st::INVALID_PARAMETER;
    u32 r = gp<u32>(p)[1], n = *gp<u32>(p + 0x10);
    if (auto o = r ? find(r, Object::Resource) : nullptr) {
        for (u32 h : o->parts) drop(h);
        drop(r);
        return st::SUCCESS;
    }
    for (u32 i = 0; i < n; ++i) drop(gp<u32>(*gp<u64>(p + 8))[i]);
    return st::SUCCESS;
}
}  // namespace
NTSYS(NtGdiDdDDIDestroyAllocation) { return destroy_allocations(c.arg(0)); }
NTSYS(NtGdiDdDDIDestroyAllocation2) { return destroy_allocations(c.arg(0)); }

// D3DKMT_LOCK {hDevice, hAllocation, .., pages*@0x10, memory@0x18 out, flags}
NTSYS(NtGdiDdDDILock) {
    u64 p = c.arg(0);
    auto o = p ? find(gp<u32>(p)[1], Object::Allocation) : nullptr;
    if (!o) return st::INVALID_PARAMETER;
    *gp<u64>(p + 0x18) = o->memory;
    return st::SUCCESS;
}
NTSYS(NtGdiDdDDIUnlock) { return st::SUCCESS; }
// D3DKMT_LOCK2 {hDevice, hAllocation, flags, memory@0x10 out}
NTSYS(NtGdiDdDDILock2) {
    u64 p = c.arg(0);
    auto o = p ? find(gp<u32>(p)[1], Object::Allocation) : nullptr;
    if (!o) return st::INVALID_PARAMETER;
    *gp<u64>(p + 0x10) = o->memory;
    return st::SUCCESS;
}
NTSYS(NtGdiDdDDIUnlock2) { return st::SUCCESS; }

// D3DKMT_QUERYVIDEOMEMORYINFO {hProcess, hAdapter, group, budget@0x10, usage, reserved, can be reserved}
NTSYS(NtGdiDdDDIQueryVideoMemoryInfo) {
    u64 p = c.arg(0);
    if (!p || !is_adapter(*gp<u32>(p + 8))) return st::INVALID_PARAMETER;
    u64 total = shared_memory_budget(), used = 0;
    {
        std::lock_guard lk(g_mu);
        for (auto& [h, o] : g_objects)
            if (o->type == Object::Allocation) used += o->size;
    }
    bool shared = *gp<u32>(p + 0xC) == 1;  // the adapter has no memory of its own
    gp<u64>(p + 0x10)[0] = shared ? total : 0;
    gp<u64>(p + 0x10)[1] = shared ? used : 0;
    gp<u64>(p + 0x10)[2] = 0;
    gp<u64>(p + 0x10)[3] = shared ? total / 2 : 0;
    return st::SUCCESS;
}

// D3DKMT_QUERYSTATISTICS {Type@0, AdapterLuid@4, hProcess@0x10, QueryResult@0x18, Query*@end}
NTSYS(NtGdiDdDDIQueryStatistics) {
    u64 p = c.arg(0);
    if (!p || !is_luid(gp<u32>(p + 4))) return st::INVALID_PARAMETER;
    u32 type = *gp<u32>(p);
    bool gpu = *gp<u32>(p + 4) == kGpuLuidLow;
    u64 out = p + 0x18;
    auto used_bytes = [] {
        u64 used = 0;
        std::lock_guard lk(g_mu);
        for (auto& [h, o] : g_objects)
            if (o->type == Object::Allocation) used += o->size;
        return used;
    };
    switch (type) {
    case 0:  // ADAPTER
        std::memset(gp<void>(out), 0, 0x308);
        gp<u32>(out)[0] = 1;            // NbSegments (1 shared aperture segment)
        gp<u32>(out)[1] = 1;            // NodeCount (1 3D engine node)
        gp<u32>(out)[2] = gpu ? 1 : 0;  // VidPnSourceCount
        gp<u32>(out)[3] = 1;            // VSyncEnabled
        return st::SUCCESS;
    case 1:  // PROCESS
        std::memset(gp<void>(out), 0, 0x90);
        return st::SUCCESS;
    case 2:  // PROCESS_ADAPTER
        std::memset(gp<void>(out), 0, 0x100);
        gp<u32>(out)[0] = 1;
        gp<u32>(out)[1] = 1;
        gp<u32>(out)[2] = gpu ? 1 : 0;
        return st::SUCCESS;
    case 3: {  // SEGMENT
        std::memset(gp<void>(out), 0, 0x98);
        u64 used = used_bytes();
        gp<u64>(out)[0] = shared_memory_budget();  // CommitLimit
        gp<u64>(out)[1] = used;                    // BytesCommitted
        gp<u64>(out)[2] = used;                    // BytesResident
        *gp<u32>(out + 0x28) = 1;                  // Aperture (shared system memory)
        return st::SUCCESS;
    }
    case 4:  // PROCESS_SEGMENT
        std::memset(gp<void>(out), 0, 0xD8);
        *gp<u64>(out) = used_bytes();
        return st::SUCCESS;
    case 5:  // NODE
        std::memset(gp<void>(out), 0, 0x260);
        return st::SUCCESS;
    case 6:  // PROCESS_NODE
        std::memset(gp<void>(out), 0, 0x110);
        return st::SUCCESS;
    case 7:  // VIDPNSOURCE
        std::memset(gp<void>(out), 0, 0xE0);
        return st::SUCCESS;
    case 8:  // PROCESS_VIDPNSOURCE
        std::memset(gp<void>(out), 0, 0x50);
        return st::SUCCESS;
    case 9:   // PROCESS_SEGMENT_GROUP
    case 10:  // PHYSICAL_ADAPTER
        std::memset(gp<void>(out), 0, 0x40);
        return st::SUCCESS;
    }
    PN_TRACE("[dxgk] query statistics type %u is not known", type);
    return st::INVALID_PARAMETER;
}

// D3DKMT_CONFIGURESHAREDRESOURCE {hDevice, hResource, IsDxgi, hProcess, AllowAccess}
NTSYS(NtGdiDdDDIConfigureSharedResource) { return st::SUCCESS; }

namespace {
using Entry = std::shared_ptr<Object>;
struct Shared : pn::Object {
    Shared() : pn::Object(pn::ObjType::Graphics) {}
    std::vector<Entry> objects;
};
}  // namespace
// NtGdiDdDDIShareObjects(count, D3DKMT_HANDLE*, OBJECT_ATTRIBUTES*, access, handle* out)
NTSYS(NtGdiDdDDIShareObjects) {
    auto o = std::make_shared<Shared>();
    for (u32 i = 0; i < c.arg32(0); ++i) {
        std::lock_guard lk(g_mu);
        auto it = g_objects.find(gp<u32>(c.arg(1))[i]);
        if (it == g_objects.end()) return st::INVALID_PARAMETER;
        o->objects.push_back(it->second);
    }
    *gp<u64>(c.arg(4)) = handles().insert(o, c.arg32(3));
    return st::SUCCESS;
}

// NtUserHwndQueryRedirectionInfo(hwnd, type, out, size): DXGI, about to show a frame, asks what DWM
// keeps of the window, and then whether there is a DWM at all.
NTSYS(NtUserHwndQueryRedirectionInfo) {
    show_composition(false);
    return 0;
}

// The frame of a flip model swap chain is used up: another one may come, and the program may draw on this
// one's texture again. Direct3D 12 waits for that by a shared fence {value@0x1E0, handle@0x1F8}.
// How many frames a device may have under way is counted by a semaphore: PresentLimitSemaphore@0x160. For a
// swap chain of DirectComposition nothing is there, although the system calls show a wait for the semaphore just
// before, on the same thread (th; null for other swap chains). Without it every frame after the third would wait for two seconds.
static void frame_done(u64 p, Thread* th) {
    NTSTATUS s;
    if (u64 h = *gp<u64>(p + 0x1F8))
        if (auto o = ref_as<Shared>(h, pn::ObjType::Graphics, s))
            for (auto& f : o->objects)
                if (f->type == Object::Fence) signal(f, *gp<u64>(p + 0x1E0));
    if (u64 h = *gp<u64>(p + 0x160))
        if (auto sem = ref_as<Semaphore>(h, pn::ObjType::Semaphore, s)) {
            std::lock_guard lk(wait_mutex());
            sem->add(1, nullptr);
        }
    if (auto slot = th ? std::move(th->frame_slot) : nullptr; slot && !*gp<u64>(p + 0x160)) {
        std::lock_guard lk(wait_mutex());
        slot->add(1, nullptr);
    }
}

// Memory for a frame, of an earlier one of the same size if there is one: new memory for each has to be cleared by
// Linux first, a page at a time.
static std::shared_ptr<Frame> new_frame(size_t pixels) {
    static auto& mu = *new std::mutex;  // never destroyed: frames may outlive everything
    static auto& spare = *new std::vector<std::vector<u32>>;
    auto f = std::shared_ptr<Frame>(new Frame, [](Frame* old) {
        if (!old->pixels.empty()) {
            std::lock_guard lk(mu);
            if (spare.size() >= 4) spare.erase(spare.begin());
            spare.push_back(std::move(old->pixels));
        }
        delete old;
    });
    if (!pixels) return f;
    {
        std::lock_guard lk(mu);
        for (auto& s : spare)
            if (s.size() == pixels) {
                f->pixels = std::move(s);
                std::swap(s, spare.back());
                spare.pop_back();
                break;
            }
    }
    f->pixels.resize(pixels);
    return f;
}

// A present to DirectComposition. The token at 0x168 {model, ...} says how: 2 is a frame of a swap
// chain {fence value@0x178, surface handle@0x180}, 7 the end of drawing on the surfaces' texture.
static NTSTATUS present_composed(Thread* th, u64 p, u32 flags, const std::shared_ptr<Object>& src, bool rgba) {
    u32 model = *gp<u32>(p + 0x168);
    auto& a = src->what;
    auto f = new_frame(model == 2 ? size_t(a.width) * a.height : 0);
    f->width = static_cast<i32>(a.width);
    f->height = static_cast<i32>(a.height);
    if (model == 7) {
        f->source = src;
        f->live = gp<u8>(src->memory);
        f->pitch = a.pitch;
        show_texture(f);
        return st::SUCCESS;
    }
    if (model != 2) {
        PN_INFO("[dxgk] present flags %x with token model %u is not supported", flags, model);
        return st::NOT_SUPPORTED;
    }
    // The program may have drawn only some rectangles {count@0x494, up to 16 of them}; the rest stays as it was.
    std::vector<Rect> parts{{0, 0, f->width, f->height}};
    auto last = shown_frame(*gp<u64>(p + 0x180));
    if (u32 n = *gp<u32>(p + 0x494); n && n <= 16 && last && last->width == f->width && last->height == f->height && !last->pixels.empty()) {
        f->pixels = last->pixels;
        parts.assign(gp<Rect>(p + 0x498), gp<Rect>(p + 0x498) + n);
    }
    for (Rect r : parts) {
        r = intersect(r, {0, 0, f->width, f->height});
        for (i32 y = r.top; y < r.bottom; ++y) {
            const u32* in = gp<u32>(src->memory + u64(y) * a.pitch);
            u32* out = f->pixels.data() + size_t(y) * a.width;
            if (!rgba) std::copy(in + r.left, in + std::max(r.left, r.right), out + r.left);
            else
                for (i32 x = r.left; x < r.right; ++x) out[x] = (in[x] & 0xFF00FF00) | (in[x] >> 16 & 0xFF) | (in[x] & 0xFF) << 16;
        }
    }
    f->opaque = a.format == 88;
    if (!show_frame(*gp<u64>(p + 0x180), f)) return st::INVALID_HANDLE;
    frame_done(p, th);
    return st::SUCCESS;
}

// D3DKMT_PRESENT {hContext, hWindow@8, source@0x10, hSource@0x14, hDestination, colour@0x1C, destination rect@0x20,
// source rect@0x30, sub rects@0x40, rects*@0x48, present count@0x50, interval@0x54, flags@0x58, ...}
NTSYS(NtGdiDdDDIPresent) {
    u64 p = c.arg(0);
    auto ctx = p ? find(*gp<u32>(p), Object::Context) : nullptr;
    auto src = p ? find(*gp<u32>(p + 0x14), Object::Allocation) : nullptr;
    u32 flags = p ? *gp<u32>(p + 0x58) : 0;
    PN_TRACE("    present to %llx, flags %x, interval %u, %u rects", p ? *gp<u64>(p + 8) : 0, flags, p ? *gp<u32>(p + 0x54) : 0, p ? *gp<u32>(p + 0x40) : 0);
    if (!ctx || !src || !src->memory) return st::INVALID_PARAMETER;
    auto& a = src->what;
    // DXGI formats: B8G8R8A8, B8G8R8X8 and R8G8B8A8, each with their sRGB and typeless kin.
    bool bgra = (a.format >= 87 && a.format <= 88) || (a.format >= 90 && a.format <= 93), rgba = a.format >= 27 && a.format <= 29;
    if (!bgra && !rgba) {
        PN_INFO("[dxgk] a frame of format %u is not supported", a.format);
        return st::NOT_SUPPORTED;
    }
    Rect to = *gp<Rect>(p + 0x20), from = *gp<Rect>(p + 0x30);
    PN_TRACE("    from %d,%d,%d,%d to %d,%d,%d,%d", from.left, from.top, from.right, from.bottom, to.left, to.top, to.right, to.bottom);
    {
        std::unique_lock lk(g_mu);  // the frame has to be drawn
        if (!g_work_done.wait_for(lk, std::chrono::milliseconds(500), [&] { return ctx->pending == 0 && ctx->work.empty(); }))
            PN_INFO("[dxgk] a frame is not ready after 500 ms");
    }
    if (!(flags & 1) && !*gp<u64>(p + 8)) return present_composed(c.th, p, flags, src, rgba);  // not Blt
    UserGuard lock;
    Window* w = window(*gp<u64>(p + 8));
    if (!w) return st::INVALID_PARAMETER;
    if (!(flags & 0x40)) to = Rect{0, 0, w->client().width(), w->client().height()};  // DstRectValid
    if (!(flags & 0x80)) from = Rect{0, 0, static_cast<i32>(a.width), static_cast<i32>(a.height)};  // SrcRectValid
    auto b = std::make_shared<Bitmap>();
    b->width = static_cast<i32>(a.width);
    b->height = static_cast<i32>(a.height);
    b->dib_bits = src->memory;
    b->dib_stride = a.pitch;
    u64 h = window_dc(w, false);
    if (auto d = dc_get(h)) put_frame(*d, to, *b, from, rgba);
    release_dc(h);
    if (!(flags & 1)) frame_done(p, nullptr);  // a window's swap chain names its semaphore
    return st::SUCCESS;
}

// D3DKMT_GETSCANLINE {hAdapter, source, in the vertical blank:8 @8 out, line@0xC out}: Direct3D 9 asks until
// the picture is where it wants to present. There is no such beam: a clock tells, at 60 pictures a second.
NTSYS(NtGdiDdDDIGetScanLine) {
    u64 p = c.arg(0);
    if (!p || !is_adapter(*gp<u32>(p))) return st::INVALID_PARAMETER;
    u64 height = static_cast<u64>(screen()->height), blank = blank_lines(u32(height));
    u64 line = display_clock() % kPicture * (height + blank) / kPicture;
    *gp<u8>(p + 8) = line >= height;
    *gp<u32>(p + 0xC) = static_cast<u32>(line >= height ? 0 : line);
    return st::SUCCESS;
}

// D3DKMT_WAITFORVERTICALBLANKEVENT {hAdapter, hDevice, source}: browsers begin a picture when this returns. Where it
// fails they sleep instead, after the work is done, and miss every other picture.
NTSYS(NtGdiDdDDIWaitForVerticalBlankEvent) {
    u64 p = c.arg(0);
    if (!p || !is_adapter(*gp<u32>(p)) || *gp<u32>(p + 8)) return st::INVALID_PARAMETER;
    const u64 now = display_clock(), height = static_cast<u64>(screen()->height), all = height + blank_lines(u32(height));
    const u64 blank = now / kPicture * kPicture + kPicture * height / all, until = blank > now ? blank : blank + kPicture;
    timespec t{time_t(until / 1'000'000'000), long(until % 1'000'000'000)};
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &t, nullptr) == EINTR) {}
    return st::SUCCESS;
}

// D3DKMT_CREATEDCFROMMEMORY {memory*, format, width, height, pitch, hdc, colours*, hDc@0x28 out, hBitmap out}
NTSYS(NtGdiDdDDICreateDCFromMemory) {
    u64 p = c.arg(0);
    if (!p || !*gp<u64>(p)) return st::INVALID_PARAMETER;
    u32 format = *gp<u32>(p + 8);
    if (format != 21 && format != 22) {  // A8R8G8B8, X8R8G8B8
        PN_INFO("[dxgk] a DC on format %u is not supported", format);
        return st::INVALID_PARAMETER;
    }
    auto b = std::make_shared<Bitmap>();
    b->width = gp<i32>(p + 0xC)[0];
    b->height = gp<i32>(p + 0xC)[1];
    b->dib_bits = *gp<u64>(p);
    b->dib_stride = gp<u32>(p + 0xC)[2];
    if (b->width <= 0 || b->height <= 0 || b->dib_stride < u32(b->width) * 4) return st::INVALID_PARAMETER;
    *gp<u64>(p + 0x30) = gdi_insert(b);
    *gp<u64>(p + 0x28) = new_dc(b, true)->handle;
    return st::SUCCESS;
}
// {hDc, hBitmap}
NTSYS(NtGdiDdDDIDestroyDCFromMemory) {
    u64 p = c.arg(0);
    if (!p) return st::INVALID_PARAMETER;
    gdi_delete(gp<u64>(p)[0]);
    gdi_delete(gp<u64>(p)[1]);
    return st::SUCCESS;
}

// D3DKMT_RENDER {hContext, offset, length, allocations, patches, commands*@0x18 out, size, list*@0x28 out,
// size, patches*@0x38 out, size, flags@0x44, ...}
NTSYS(NtGdiDdDDIRender) {
    u64 p = c.arg(0);
    auto o = p ? find(*gp<u32>(p), Object::Context) : nullptr;
    if (!o) return st::INVALID_PARAMETER;
    // d3d10warp.dll draws by itself, on threads of its own. What it sends is SYNC {size, event,
    // event}, the events nought when nobody has to wait, and it looks for SYAK in the same place.
    u32* command = gp<u32>(o->memory + gp<u32>(p)[1]);
    if (gp<u32>(p)[2] >= 0x18 && command[0] == 0x434E5953) {
        if (*reinterpret_cast<u64*>(command + 2) || *reinterpret_cast<u64*>(command + 4)) PN_INFO("[dxgk] SYNC with events is not implemented");
        command = gp<u32>(o->memory);
        command[0] = 0x4B415953;
        command[1] = 8;
        std::lock_guard lk(g_mu);
        ++o->pending;
    } else {
        PN_INFO("[dxgk] command %08x (%u bytes) is not known", command[0], gp<u32>(p)[2]);
    }
    *gp<u64>(p + 0x18) = o->memory;
    *gp<u32>(p + 0x20) = kCommands;
    *gp<u64>(p + 0x28) = o->memory + kCommands;
    *gp<u32>(p + 0x30) = kAllocations;
    *gp<u64>(p + 0x38) = o->memory + kCommands + kAllocations * 8;
    *gp<u32>(p + 0x40) = kPatches;
    return st::SUCCESS;
}

// D3DKMT_GETDEVICESTATE {hDevice, type, state}
NTSYS(NtGdiDdDDIGetDeviceState) {
    u64 p = c.arg(0);
    if (!p || !find(*gp<u32>(p), Object::Device)) return st::INVALID_PARAMETER;
    switch (gp<u32>(p)[1]) {
    case 1: gp<u32>(p)[2] = 1; return st::SUCCESS;  // execution: active
    case 3: gp<u32>(p)[2] = 0; return st::SUCCESS;  // reset: none happened
    }
    PN_INFO("[dxgk] device state %u is not known", gp<u32>(p)[1]);
    return st::INVALID_PARAMETER;
}

// D3DKMT_ESCAPE {hAdapter, hDevice, type, flags, data*, size, hContext}: what d3d10warp.dll tells its
// kernel half. 4 {context} is a context's start, 0xC {fence} the end of the work of one Render.
NTSYS(NtGdiDdDDIEscape) {
    u64 p = c.arg(0);
    if (!p) return st::INVALID_PARAMETER;
    u64 data = *gp<u64>(p + 0x10);
    u32 size = *gp<u32>(p + 0x18), code = gp<u32>(p)[2] == 0 && data && size >= 4 ? *gp<u32>(data) : ~0u;
    if (code == 0xC) {
        if (auto o = find(*gp<u32>(p + 0x1C), Object::Context)) {
            commands_done(o);
            std::lock_guard lk(g_mu);
            if (o->pending) --o->pending;
        }
        g_work_done.notify_all();
        return st::SUCCESS;
    }
    if (code == 4) return st::SUCCESS;
    if (*gp<u32>(p) == kGpu && have_gpu() && code == ::gpu::Escape::kMagic && size >= sizeof(::gpu::Escape))
        return gpu_escape(*gp<::gpu::Escape>(data));
    PN_INFO("[dxgk] escape type %u code %x, %u bytes, is not known", gp<u32>(p)[2], code, size);
    return st::NOT_SUPPORTED;
}

// D3DKMT_ISFEATUREENABLED {hAdapter, FeatureId, Result {Version:16, flags:16}}
NTSYS(NtDxgkIsFeatureEnabled) {
    if (!c.arg(0)) return st::INVALID_PARAMETER;
    *gp<u32>(c.arg(0) + 8) = 0;
    return st::SUCCESS;
}

// D3DKMT_GETPROPERTIES / SETPROPERTIES: what the video memory manager is told of processes
NTSYS(NtDxgkGetProperties) { return st::NOT_SUPPORTED; }
NTSYS(NtDxgkSetProperties) { return st::NOT_SUPPORTED; }

NTSYS(NtGdiDdDDISetProcessDeviceRemovalSupport) { return st::SUCCESS; }

}  // namespace pn::win32k
