#pragma once
#include <ucontext.h>

#include "nt.hpp"

namespace pn {

// Windows 11 is made for ARMv8.1 and later: its libraries use the atomic instructions that came with it everywhere, and
// some of ARMv8.3. Phones with Cortex-A53, A57, A72 or A73 (Snapdragon 680, for example) are ARMv8.0, where those
// instructions are illegal. The kernel does their work there. POCKETNT_OLD_CPU=1 makes a newer phone behave as such a one.
bool old_cpu();

// AT_HWCAP, without what the processor is supposed not to have.
unsigned long processor_features();

// Does what the atomic instruction at pc does and goes on behind it. False: it is another instruction. The program's
// memory is used as it is: a fault in it arrives as a signal while this runs.
bool run_atomic(ucontext_t* uc);
bool atomic_only_reads(u32 instruction);

// For POCKETNT_OLD_CPU: makes those instructions in a program's code illegal, in a way run_atomic understands.
void take_atomics_away(void* code, size_t size);

}  // namespace pn
