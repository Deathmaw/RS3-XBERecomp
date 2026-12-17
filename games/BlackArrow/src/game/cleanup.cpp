// Black Arrow (2026-12-16, Rainbow Six 3's fix at its addresses: RS3 0x219850 = 0x293530, the waiting chain at actor +0x108
// (RS3 +0x104), the infos' count [0x5C910C] (RS3 [0x500DDC]), RS3 0x23F7C0 = 0x2B9930; the same gate at 0x29356D).
// FIX (2026-12-16, the mouse jitter the user felt late in a mission): ULevel::CleanupDestroyed at 0x219850 (thiscall
// (bForce), ret 4). As in Unreal Engine 2 it counts the actors waiting to be destroyed (level +0x3948, chained at actor
// +0x104) and returns unless 128 wait, or bForce; this build adds a third: [0x500DDC] reaching 256, the count of the
// array at 0x500DD8, the projectors' render infos (added at 0x23F7C0 from a projector: its m_Type +0x308, matrix
// +0x444; emptied at 0x238340). A pass walks every actor in the level (the Actors array at level +0x30, count +0x34,
// ~10000 in a mission) clearing references to the waiting ones, property by property: 12-16 ms. With the marks kept
// longer (footprints.cpp: rings of up to 2048 decals) the infos pass 256 a few minutes into a mission and stay there,
// and from then on every destroyed actor (a bullet, an effect) forced a pass: measured up to 19 a second, the single
// 20 ms frames felt as jitter. The infos' count no longer forces a pass: actors wait for 128 as with few marks (they
// are only freed by a pass, after their references are cleared, so waiting is safe). With XBE_PERF the passes are
// logged once a second ('cleanup:': why, their time, the actors walked).
#include <algorithm>
#include <chrono>

#include "core/diag.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

namespace {

struct Stats {
    uint32_t calls = 0, passes = 0, by_count = 0, by_global = 0, by_force = 0;
    uint32_t waiting_max = 0, actors_max = 0, global_max = 0;
    double ms = 0, ms_max = 0;
    std::chrono::steady_clock::time_point second = std::chrono::steady_clock::now();
} g_stats;

}  // namespace

X86_EXTERN_FUNC(__imp__sub_00293530);
X86_FUNC(sub_00293530) {
    uint32_t level = ctx.ecx, force = X86_MEM32(ctx.esp + 4);
    uint32_t waiting = 0;
    for (uint32_t a = X86_MEM32(level + 0x3948); a && waiting < 128; a = X86_MEM32(a + 0x108)) waiting++;
    if (!force && waiting < 128) {
        // the game's own way out, the infos' count left out: unforced it first calls the level's vtable 0x8C (RS3 0x219868, here 0x293548),
        // then returns when fewer than 128 wait
        X86Context saved = ctx;
        ctx.ecx = level;
        kernel::CallGuest(ctx, X86_MEM32(X86_MEM32(level) + 0x8C), {});
        ctx = saved;
        ctx.esp += 8;  // the return address and bForce (ret 4)
        return;
    }
    if (!diag::Perf()) {
        __imp__sub_00293530(ctx, base);
        return;
    }
    uint32_t global = X86_MEM32(0x5C910C), actors = X86_MEM32(level + 0x34);
    bool pass = waiting && (force || waiting >= 128 || global >= 256);
    auto t0 = std::chrono::steady_clock::now();
    __imp__sub_00293530(ctx, base);
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    Stats& s = g_stats;
    s.calls++;
    if (pass) {
        s.passes++;
        if (force) s.by_force++;
        else if (waiting >= 128) s.by_count++;
        else s.by_global++;
        s.ms += ms;
        s.ms_max = std::max(s.ms_max, ms);
        s.waiting_max = std::max(s.waiting_max, waiting);
        s.actors_max = std::max(s.actors_max, actors);
    }
    s.global_max = std::max(s.global_max, global);
    auto now = std::chrono::steady_clock::now();
    if (now - s.second < std::chrono::seconds(1)) return;
    s.second = now;
    if (s.passes)
        LOGR("cleanup: %u calls, %u passes (%u by 128 waiting, %u by the global array at 256, %u forced), %.1f ms in "
             "all, the longest %.1f | up to %u waiting, %u actors walked, the global array up to %u",
             s.calls, s.passes, s.by_count, s.by_global, s.by_force, s.ms, s.ms_max, s.waiting_max, s.actors_max,
             s.global_max);
    s = Stats{};
    s.second = now;
}
