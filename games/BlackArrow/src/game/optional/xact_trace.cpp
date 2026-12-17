// A trace of the game's calls into XACT (its sound driver, 0x2F4000-0x2FD000, calling the XACT API at 0x44FB6D-0x4500F2)
// into the F9 sound record (dsound::NoteText): each call's caller, arguments, result and the first word behind each
// pointer argument after it (out values: cue pointers, notifications). For the Rendezvous line whose name piece XACT
// stops before it plays (HANDOFF, dialogue; 2026-11-18). GetNotification is noted only when it returns one.
#include <cstdint>
#include <cstdio>

#include "kernel/memory.h"
#include "xdk/hle.h"

namespace dsound {
void NoteText(uint32_t obj, const char* text);  // xdk/dsound.cpp
}

namespace {

using Fn = void (*)(X86Context&, uint8_t*);

bool Pointer(uint32_t v) { return v >= 0x10000 && mem::IsCommitted(v) && mem::IsCommitted(v + 3); }

void Call(X86Context& ctx, uint8_t* base, uint32_t addr, Fn original) {
    uint32_t esp = ctx.esp;
    uint32_t ret = X86_MEM32(esp), a[5];
    for (int i = 0; i < 5; i++) a[i] = X86_MEM32(esp + 4 + 4 * i);
    uint32_t before[5];
    for (int i = 0; i < 5; i++) before[i] = Pointer(a[i]) ? X86_MEM32(a[i]) : 0;
    original(ctx, base);
    uint32_t r = ctx.eax;
    if (addr == 0x44FE3E && r != 0) return;  // GetNotification: none waiting
    char text[160];
    int n = std::snprintf(text, sizeof(text), "xact %X from %X (%X %X %X %X %X) = %X", addr, ret, a[0], a[1], a[2], a[3],
                          a[4], r);
    for (int i = 0; i < 5 && n < int(sizeof(text)) - 24; i++) {
        if (!Pointer(a[i])) continue;
        uint32_t after = X86_MEM32(a[i]);
        if (after != before[i] || addr == 0x44FE3E)
            n += std::snprintf(text + n, sizeof(text) - n, " [%d]%X->%X", i, before[i], after);
    }
    // a notification: its first words (type, then the cue and the rest)
    if (addr == 0x44FE3E && Pointer(a[2]) && n < int(sizeof(text)) - 40)
        std::snprintf(text + n, sizeof(text) - n, " note %X %X %X %X %X", X86_MEM32(a[2]), X86_MEM32(a[2] + 4),
                      X86_MEM32(a[2] + 8), X86_MEM32(a[2] + 12), X86_MEM32(a[2] + 16));
    dsound::NoteText(0, text);
}

}  // namespace

#define XACT_TRACE(addr)                                                    \
    X86_EXTERN_FUNC(__imp__sub_##addr);                                     \
    X86_FUNC(sub_##addr) { Call(ctx, base, 0x##addr, __imp__sub_##addr); }

XACT_TRACE(0044FB6D)
XACT_TRACE(0044FBAC)
XACT_TRACE(0044FBEF)
XACT_TRACE(0044FC32)
XACT_TRACE(0044FC71)
XACT_TRACE(0044FCAC)
XACT_TRACE(0044FCEB)
// XACT_TRACE(0044FD0B)  (every frame: positions and the listener, filled the record)
// XACT_TRACE(0044FD74)  (every frame: positions and the listener, filled the record)
XACT_TRACE(0044FDC8)
XACT_TRACE(0044FE03)
XACT_TRACE(0044FE3E)
XACT_TRACE(0044FE7D)
// XACT_TRACE(0044FEB5)  (every frame: positions and the listener, filled the record)
// XACT_TRACE(0044FECD)  (every frame: positions and the listener, filled the record)
XACT_TRACE(0044FF35)
XACT_TRACE(0044FF60)
XACT_TRACE(0044FF93)
XACT_TRACE(0044FFC6)
XACT_TRACE(0044FFF9)
XACT_TRACE(00450030)
XACT_TRACE(00450063)
XACT_TRACE(00450096)
// XACT_TRACE(0045009B)  (every frame: positions and the listener, filled the record)
XACT_TRACE(004500C4)
XACT_TRACE(004500ED)
XACT_TRACE(004500F2)
