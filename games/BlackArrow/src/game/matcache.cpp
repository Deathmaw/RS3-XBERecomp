// FIX (2026-12-16, Rainbow Six 3's fix at Black Arrow's addresses: RS3 0x2BA280 = 0x335F40, 0x2B70C0 = 0x332D70,
// 0x11170 = 0x11140, its callers 0x2BAD43 / 0x2BADF0 = 0x33693C / 0x3369E1; the same code, no size check either).
// Rainbow Six 3: a crash each time at one spot of a mission (the team ordered to secure a hostage), in 0x2B70C0
// reading a material's built state that held another's data (a stage count of 0x3F48E848, world coordinates).
// 0x2BA280 (thiscall device, (material, ?, ?), ret 0xC) keeps a material's built state at material +0x44: an entry of
// two slots { +0 count, +4 generation, +8 state } and { +0C, +10, +14 } (the second while [device +0x29A14] +0x1A0 is
// set), a state count x 0x238 bytes, allocated once (0x2BAD20 / 0x2BADCC through 0x11170, GMalloc's Malloc, size in
// edx) for the pass count [device +0x29A14] +0x52C of that time. A rebuild (the generation [0x4DF218] changed) copies
// the current pass count's bytes into the same state (0x2BAD92 / 0x2BAE48) with no size check. Measured: a material
// made for 1 pass rebuilt with 2, 568 bytes written past its block, the crash 8 ms on. Its states are now allocated
// with room for kReserve passes (the bytes past the first count are only ever copied into, never constructed), and a
// rebuild with more passes than that is logged
#include <algorithm>

#include "core/log.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

namespace {
constexpr uint32_t kStateSize = 0x238, kReserve = 4;
}

X86_EXTERN_FUNC(__imp__sub_00011140);
X86_FUNC(sub_00011140) {
    uint32_t ret = X86_MEM32(ctx.esp);
    if (ret == 0x33693C || ret == 0x3369E1) ctx.edx = std::max(ctx.edx, kReserve * kStateSize);
    __imp__sub_00011140(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_00335F40);
X86_FUNC(sub_00335F40) {
    uint32_t device = ctx.ecx, material = X86_MEM32(ctx.esp + 4), ret = X86_MEM32(ctx.esp);
    __imp__sub_00335F40(ctx, base);
    uint32_t entry = material ? X86_MEM32(material + 0x44) : 0;
    if (!entry) return;
    uint32_t opts = X86_MEM32(device + 0x29A14), passes = X86_MEM32(opts + 0x52C);
    if (passes <= kReserve) return;
    static uint32_t told = 0;
    if (told++ < 8)
        LOGR("rs3ba: material %08X built with %u passes, past the %u its state has room for (return %08X)", material,
             passes, kReserve, ret);
}
