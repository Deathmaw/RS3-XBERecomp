// Hooks for default.xbe. A strong definition replaces the recompiled function at that address, for example:
//
// #include "xdk/hle.h"
//
// X86_EXTERN_FUNC(__imp__sub_00012345);
// X86_FUNC(sub_00012345) {
//     __imp__sub_00012345(ctx, base);  // the original
// }
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

// FIX (2026-12-04): the disc security check XapiInitProcess makes (sub_000A03C2, called at 0xA05F3, no arguments,
// plain ret; success is eax >= 0). RS3's certificate (+0x1D8 bit 0) asks for READ DVD STRUCTURE of the disc's
// security sector, which loose game files cannot give, so it failed, XapiInitProcess took the bad media path and
// never mounted Z: (the INI files: "Core.Errors.MisingIni", the black screen). The game files stand in for the disc:
// pass it, as its own "no check needed" path does (0xA0406: eax 0).
X86_FUNC(sub_000A03C2) {
    LOG_FIRST(1, "rs3: disc security check passed (the game files stand in for the disc)");
    ctx.eax = 0;
    ctx.esp += 4;  // a full replacement pops the return address itself
}

// FIX (2026-12-04): movies at their own rate. The game decodes and advances one Bink frame per game frame
// (sub_002BC000: BinkDoFrame 0x4098F0, then BinkNextFrame 0x409F00, both stdcall, one argument), so above 30 fps they
// ran fast. The SDK's pacing (runtime\xdk\bink.cpp) asks the guest BinkWait, which RS3 does not link (BinkDoFrame is
// 0 in config\game.toml so it stays off): here a host clock does it. A frame is decoded and advanced only once the
// movie's frame time (Bink header: +0x14 FrameRate, +0x18 FrameRateDiv) has passed; otherwise both are skipped and
// the last decoded frame is shown again. Bink's sound plays on its own and is not touched.
namespace {
std::mutex g_bink_lock;
struct BinkPace {
    std::chrono::steady_clock::time_point next;
    bool held = false;
    uint32_t frame = 0;
};
std::unordered_map<uint32_t, BinkPace> g_bink;
}  // namespace

X86_EXTERN_FUNC(__imp__sub_004098F0);
X86_FUNC(sub_004098F0) {
    uint32_t bink = X86_MEM32(ctx.esp + 4);
    if (bink) {
        uint32_t rate = X86_MEM32(bink + 0x14), div = X86_MEM32(bink + 0x18);
        auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(g_bink_lock);
        auto [it, added] = g_bink.try_emplace(bink, BinkPace{now, false});
        uint32_t frame = X86_MEM32(bink + 0xC);
        bool restarted = frame < it->second.frame;  // a new movie at the same address
        it->second.frame = frame;
        if (added)
            LOGR("rs3: movie 0x%08X: %ux%u, %u frames, rate %u / %u, frame %u", bink, X86_MEM32(bink), X86_MEM32(bink + 4),
                 X86_MEM32(bink + 8), rate, div, frame);
        if (added || restarted) it->second.next = now;
        double fps = div ? double(rate) / div : 0;
        if (fps >= 5 && fps <= 120) {
            if (now < it->second.next) {
                it->second.held = true;
                ctx.eax = 0;
                ctx.esp += 8;
                return;
            }
            auto step = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / fps));
            // a long stall (loading) does not make the movie race to catch up
            it->second.next = std::max(it->second.next + step, now - step);
        }
        it->second.held = false;
    }
    __imp__sub_004098F0(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_00409F00);
X86_FUNC(sub_00409F00) {
    uint32_t bink = X86_MEM32(ctx.esp + 4);
    {
        std::lock_guard<std::mutex> lock(g_bink_lock);
        auto it = g_bink.find(bink);
        if (it != g_bink.end() && it->second.held) {
            it->second.held = false;
            ctx.esp += 8;
            return;
        }
    }
    __imp__sub_00409F00(ctx, base);
}

// The automatic "Xbox Live sign in" screen ("NOT INITIALIZED", 2026-12-05). 0x352A60 runs after the profile: its
// Live check (0x306A80, the one XOnline call made, thunk 0x387A14 -> 0x38EA5D) fails with
// XONLINE_E_NOT_INITIALIZED (the runtime has no XOnline object [0x4C7EF8]), and then the sign-in screen opens when
// XNetGetEthernetLinkStatus says a cable is in (the runtime always does: system link needs it) and 0xD3E15 returns 1
// (its system setting 0x11 has no 0x04 flag). 0xD3E15 answers 2 to that one caller (return address 0x352AC7), as
// with the flag set: 0x352A60 returns 0, the way a console with no Live goes, straight to the menu. Its other caller
// (0x165530) gets the real answer.
X86_EXTERN_FUNC(__imp__sub_000D3E15);
X86_FUNC(sub_000D3E15) {
    if (X86_MEM32(ctx.esp) == 0x352AC7) {
        static std::atomic<int> n{0};
        if (n++ < 3) LOGR("rs3: Xbox Live sign-in screen skipped");
        ctx.eax = 2;
        ctx.esp += 4;
        return;
    }
    __imp__sub_000D3E15(ctx, base);
}

namespace {
// a guest string at p as text: UTF-16 (Unreal's TCHAR on the Xbox) when its second byte is 0, else 8 bit
std::string GuestText(uint8_t* base, uint32_t p) {
    if (p < 0x10000 || (p >= 0x8000000 && p < 0x80000000) || p >= 0x84000000) return "(not a pointer)";
    std::string s;
    bool wide = X86_MEM8(p + 1) == 0;
    for (uint32_t i = 0; i < 400; i++) {
        uint32_t c = wide ? X86_MEM16(p + i * 2) : X86_MEM8(p + i);
        if (!c) break;
        s += c < 0x80 ? char(c) : '?';
    }
    return s;
}
}  // namespace

// Kept (cheap, names every fatal error; 2026-12-04): 0x16CB0 is Unreal's critical error handler (FOutputDeviceError::Serialize: sets
// GIsCriticalError 0x4DF22C, then loops forever at 0x16D00: the black screen after the loading screen). Logs the
// message and who raised it before the original runs.
X86_EXTERN_FUNC(__imp__sub_00016CB0);
X86_FUNC(sub_00016CB0) {
    uint32_t sp = ctx.esp;
    LOGR("rs3: critical error: \"%s\"", GuestText(base, X86_MEM32(sp + 4)).c_str());
    LOGR("rs3: critical error arg 2: 0x%08X \"%s\"", X86_MEM32(sp + 8), GuestText(base, X86_MEM32(sp + 8)).c_str());
    std::string who;
    for (int i = 0, n = 0; i < 96 && n < 10; i++) {
        uint32_t v = X86_MEM32(sp + i * 4);
        if (v < 0x11000 || v >= 0x433A00) continue;
        char b[12];
        std::snprintf(b, sizeof b, " %06X", v);
        who += b;
        n++;
    }
    LOGR("rs3: critical error, code addresses on the stack:%s", who.c_str());
    LOGR("rs3: critical error, ecx 0x%08X, arg 1 0x%08X", ctx.ecx, X86_MEM32(sp + 4));
    // text on the stack (a message formatted into a local buffer): runs of UTF-16 letters
    std::string text;
    for (uint32_t a = sp; a < sp + 0x1000; a += 2) {
        uint16_t c = X86_MEM16(a);
        text += c >= 0x20 && c < 0x7F ? char(c) : '|';
    }
    std::string run;
    for (char c : text + "|") {
        if (c != '|') { run += c; continue; }
        if (run.size() >= 6) LOGR("rs3: stack text: %s", run.c_str());
        run.clear();
    }
    __imp__sub_00016CB0(ctx, base);
}

// Skip Intros (2026-12-05). The boot (0x1A5DF9..0x1A5E27) plays movie cases 0 (Ubisoft logo), 1 (Red Storm logo)
// and 2 (RS_Intro) through the movie player 0x231640 (thiscall (case, 0, 0), ret 0xC), called from 0x1A5E05,
// 0x1A5E19, 0x1A5E2D. Pressing a button there (the skip check 0x16C1D0) still runs a 2 s fade per movie, so the hook
// does not call the player for them. What the player does for them:
// - case 0 starts a background prefetch (0x2F6F40, ecx = 1: thread 0x2F6EA0, handle [0x4DED48]; ~12 s, covered by
//   the unskippable logos) and sets [0x50B194] = 1. Started here, it ran into the menu load at once and crashed
//   (read of guest FFFFFFEC under 0x1A5E85, measured). Left out: the menu load (0x238FB5) starts it itself when its
//   done flags [0x4DED50] and [0x4DED54] are not both set, so it still runs, after the menu is loaded.
// - case 2 sets [0x4DECAC] = 1 (0x231A19) and every movie clears it at its end (0x23232F): it pauses the prefetch's
//   file copy (callback 0x2F5BB0 sleeps while it is set), so it stays 0 here. Left set, training froze (2026-12-05).
X86_EXTERN_FUNC(__imp__sub_00231640);
X86_FUNC(sub_00231640) {
    uint32_t from = X86_MEM32(ctx.esp), which = X86_MEM32(ctx.esp + 4);
    bool boot = from == 0x1A5E05 || from == 0x1A5E19 || from == 0x1A5E2D;
    if (!boot || which > 2 || !app::Get().skip_intros) return __imp__sub_00231640(ctx, base);
    if (which == 0) X86_MEM32(0x50B194) = 1;
    // the movie skip refusal: a press skips a movie unless [0x50B194] and [0x4DECA0] are set and [0x4DECAC] is clear
    // (0x2320DD), so the logos cannot be skipped while the prefetch starts. [0x4DECA0] starts at 1 and only the boot's
    // prefetch (thread 0x2F6EA0 with argument 1, 0x2F6ECC) clears it; started from the menu instead (argument 2) it
    // stayed 1 and every later movie, the missions' intros too, refused skips (measured 2026-12-11). Cleared here as
    // the boot would have
    if (which == 2) X86_MEM32(0x4DECA0) = 0;
    LOGR("rs3: intro movie %u skipped", which);
    ctx.esp += 16;  // return address and three arguments
}


// FIX (2026-12-15): saving crashed mid mission with "Marks kept longer" at 64x (user; it saved with the marks at
// Original). The save's export list (the saving linker's +0x94, 36-byte items, added by 0x5D0D0 from 0x2E15A9) starts
// sized to the loaded level's export count (14222 there), its storage in the special pool's texture memory (the 2 MB
// 1024x1024 texture 0x2C3B51 gives the pool 0x4DFF44), not GMalloc's. Every R6Decal the marks setting spawns
// (footprints.cpp) is an export: one past that count, 0x5D0D0 grows the list through GMalloc's Realloc (0x16800,
// vtable 0x4514BC [1]; thiscall pointer, size, tag; ret 0x0C), whose page table (+0x278, by the address's top byte)
// has no entry for the block, and it read address 0x12F0. A block GMalloc does not own is now given a new block of
// the size asked from its Malloc ([0]), the old contents copied (as far as they are mapped: the pool's memory runs on
// past the list), and the old block left to its owner.
X86_EXTERN_FUNC(__imp__sub_00016800);
X86_FUNC(sub_00016800) {
    uint32_t ptr = X86_MEM32(ctx.esp + 4), size = X86_MEM32(ctx.esp + 8), tag = X86_MEM32(ctx.esp + 0xC);
    if (!ptr || !size || X86_MEM32(ctx.ecx + (ptr >> 24) * 4 + 0x278)) {
        __imp__sub_00016800(ctx, base);
        return;
    }
    uint32_t ret = X86_MEM32(ctx.esp), allocator = ctx.ecx;
    X86Context saved = ctx;
    ctx.ecx = allocator;
    uint32_t fresh = kernel::CallGuest(ctx, X86_MEM32(X86_MEM32(allocator)), {size, tag});  // Malloc
    ctx = saved;
    uint32_t n = 0;
    while (n < size && mem::IsCommitted(ptr + n) && mem::IsCommitted(ptr + std::min(size, (n | 0xFFF) + 1) - 1))
        n = std::min(size, (n | 0xFFF) + 1);
    if (fresh) std::memcpy(base + fresh, base + ptr, n);
    static std::atomic<int> told{0};
    if (told++ < 8)
        LOGR("rs3: a block the allocator does not own (%08X) grown to %u bytes from %08X: new block %08X, %u bytes "
                 "copied (the save's list past the level's object count)", ptr, size, ret, fresh, n);
    ctx.eax = fresh;
    ctx.esp += 16;  // the return address and the three arguments (ret 0x0C)
}
