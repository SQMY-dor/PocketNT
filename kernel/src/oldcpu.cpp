#include "oldcpu.hpp"

#include <asm/hwcap.h>
#include <sys/auxv.h>

#include <cstdlib>
#include <cstring>

// The encodings are those of the Arm Architecture Reference Manual (DDI 0487), "Loads and stores".

namespace pn {

namespace {

// LDADD, LDCLR, LDEOR, LDSET, LDSMAX, LDSMIN, LDUMAX, LDUMIN, SWP and LDAPR, for each size and order.
constexpr u32 kOneMask = 0x3F200C00, kOne = 0x38200000;
// CAS and CASP.
constexpr u32 kCasMask = 0x3F207C00, kCas = 0x08207C00;

bool is_one(u32 w) {
    if ((w & kOneMask) != kOne) return false;
    const u32 op = (w >> 12) & 0xF;
    return op <= 8 || (w & 0x3FFFFC00) == 0x38BFC000;  // LDAPR
}
bool is_cas(u32 w) { return (w & kCasMask) == kCas && ((w >> 23 & 1) || !(w >> 31)); }

// The stand-ins of POCKETNT_OLD_CPU: 001x 000 in the first bits is no instruction. The bits that differ among the
// real ones are kept: 31, 30, 23, 22, 20 to 12 and 9 to 0.
constexpr u32 kGone = 0x20000000, kGoneMask = 0xFE000000;
u32 hide(u32 w) {
    const bool cas = is_cas(w);
    return kGone | u32(cas) << 24 | (w >> 30) << 22 | (w >> 22 & 3) << 20 | (w >> 12 & 0x1FF) << 10 | (w & 0x3FF);
}
u32 unhide(u32 w) {
    if ((w & kGoneMask) != kGone) return w;
    const u32 is = (w >> 22 & 3) << 30 | (w >> 20 & 3) << 22 | (w >> 10 & 0x1FF) << 12 | (w & 0x3FF);
    return is | (w >> 24 & 1 ? kCas : kOne);
}

// Constants stand at the end of functions, and some look like these instructions: text, as the "Actx" that ntdll looks
// for in activation contexts, and floats, which would be atomics on the stack pointer. Nobody compiles those.
bool is_constant(u32 w) {
    if ((w >> 5 & 31) == 31) return true;
    for (int i = 0; i < 4; ++i, w >>= 8)
        if ((w & 0xFF) < 0x20 || (w & 0xFF) > 0x7E) return false;
    return true;
}

template <class T>
u64 one(T* at, u32 op, T v) {
    using S = std::make_signed_t<T>;
    switch (op) {
        case 0: return __atomic_fetch_add(at, v, __ATOMIC_SEQ_CST);
        case 1: return __atomic_fetch_and(at, T(~v), __ATOMIC_SEQ_CST);
        case 2: return __atomic_fetch_xor(at, v, __ATOMIC_SEQ_CST);
        case 3: return __atomic_fetch_or(at, v, __ATOMIC_SEQ_CST);
        case 8: return __atomic_exchange_n(at, v, __ATOMIC_SEQ_CST);
    }
    T was = __atomic_load_n(at, __ATOMIC_RELAXED), is;
    do {
        const bool less = op < 6 ? S(was) < S(v) : was < v;
        is = (op & 1 ? less : !less) ? was : v;  // LDSMAX 4, LDSMIN 5, LDUMAX 6, LDUMIN 7
    } while (!__atomic_compare_exchange_n(at, &was, is, true, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED));
    return was;
}

template <class T>
u64 cas(T* at, T expected, T v) {
    __atomic_compare_exchange_n(at, &expected, v, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return expected;
}

// Both halves at once; what was there comes back in `expected`.
void cas_pair(u64* at, u64 expected[2], const u64 v[2]) {
    u64 a, b, x, y;
    u32 again;
    asm volatile(
        "1: ldaxp %0, %1, %5\n"
        "   cmp %0, %6\n"
        "   ccmp %1, %7, #0, eq\n"
        "   csel %2, %8, %0, eq\n"
        "   csel %3, %9, %1, eq\n"
        "   stlxp %w4, %2, %3, %5\n"  // also when they differ: only a store that succeeds says that both were read at once
        "   cbnz %w4, 1b\n"
        "   dmb ish\n"
        : "=&r"(a), "=&r"(b), "=&r"(x), "=&r"(y), "=&r"(again), "+Q"(*at)
        : "r"(expected[0]), "r"(expected[1]), "r"(v[0]), "r"(v[1])
        : "cc", "memory");
    expected[0] = a, expected[1] = b;
}

}  // namespace

bool old_cpu() {
    static const bool old = std::getenv("POCKETNT_OLD_CPU") != nullptr;
    return old;
}

unsigned long processor_features() {
    const unsigned long all = getauxval(AT_HWCAP);
    return old_cpu() ? all & (HWCAP_FP | HWCAP_ASIMD | HWCAP_EVTSTRM | HWCAP_AES | HWCAP_PMULL | HWCAP_SHA1 | HWCAP_SHA2 | HWCAP_CRC32) : all;
}

bool atomic_only_reads(u32 w) {
    w = unhide(w);
    return is_one(w) && (w >> 12 & 0xF) == 0xC;
}

bool run_atomic(ucontext_t* uc) {
    auto& m = uc->uc_mcontext;
    const u32 w = unhide(*reinterpret_cast<const u32*>(m.pc));
    const bool compare = is_cas(w);
    if (!compare && !is_one(w)) return false;
    const u32 s = w >> 16 & 31, n = w >> 5 & 31, t = w & 31, size = w >> 30;
    auto get = [&](u32 r) { return r == 31 ? 0 : u64(m.regs[r]); };
    auto set = [&](u32 r, u64 v) {
        if (r != 31) m.regs[r] = v;
    };
    const u64 at = n == 31 ? u64(m.sp) : u64(m.regs[n]);
    if (compare && !(w >> 23 & 1)) {  // CASP: pairs of registers that begin with an even one
        if (s & 1 || t & 1) return false;
        if (size) {
            u64 was[2] = {get(s), get(s + 1)};
            const u64 v[2] = {get(t), get(t + 1)};
            cas_pair(reinterpret_cast<u64*>(at), was, v);
            set(s, was[0]), set(s + 1, was[1]);
        } else {
            const u64 was = cas(reinterpret_cast<u64*>(at), u64(u32(get(s))) | get(s + 1) << 32, u64(u32(get(t))) | get(t + 1) << 32);
            set(s, u32(was)), set(s + 1, was >> 32);
        }
    } else {
        const u32 op = w >> 12 & 0xF;
        auto run = [&]<class T>(T*) -> u64 {
            T* p = reinterpret_cast<T*>(at);
            if (compare) return cas(p, T(get(s)), T(get(t)));
            if (op == 0xC) return __atomic_load_n(p, __ATOMIC_ACQUIRE);
            return one(p, op, T(get(s)));
        };
        const u64 was = size == 0 ? run((u8*)nullptr) : size == 1 ? run((u16*)nullptr) : size == 2 ? run((u32*)nullptr) : run((u64*)nullptr);
        set(compare ? s : t, was);
    }
    m.pc += 4;
    return true;
}

void take_atomics_away(void* code, size_t size) {
    auto* p = static_cast<u32*>(code);
    for (size_t i = 0; i < size / 4; ++i)
        if ((is_one(p[i]) || is_cas(p[i])) && !is_constant(p[i])) p[i] = hide(p[i]);
}

}  // namespace pn
