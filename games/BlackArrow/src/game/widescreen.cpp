// Widescreen (2026-12-08), after AARoaS's (optional\widescreen.cpp). In play the 3D view widens instead of
// stretching: the camera's projection keeps its vertical view and takes in more at the sides, and the runtime shows
// the frame at the chosen aspect (app::Widescreen, every aspect the overlay offers). The front end and cutscenes stay
// 4:3 as made (mouse.cpp tells them: no pawn, or the view on something other than the pawn): the frame is held 4:3
// (screen2d::SetMenuFrame) and the projection is the game's own. The HUD and other 2D over play is kept 4:3 in
// shape and placed at the sides or middle by the runtime (GameInfo::screen_2d).
#include "app/app.h"
#include "core/log.h"
#include "gpu/screen2d.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

namespace {
bool g_shown43 = true;  // the frame is shown 4:3: the front end, a cutscene
}  // namespace

// mouse.cpp: each update of the player's viewport
void SetShown43(bool shown) {
    g_shown43 = shown;
    gpu::screen2d::SetMenuFrame(shown);
}

void FreeLookProjection(uint8_t* base, uint32_t matrix);  // freelook.cpp
bool BuildingWorldCamera();                               // freelook.cpp

namespace {
// the projection just built at matrix, widened in play
void Widen(uint8_t* base, uint32_t matrix, uint32_t from) {
    float m0 = X86_MEMF32(matrix);
    // the same height of view, the wide frame's share more across (16:9: 0.75)
    if (app::Widescreen() && !g_shown43) X86_MEMF32(matrix) *= app::Narrow();
    // Field of View (the overlay; GameInfo::fov 90, the game's own across 4:3): the world camera in play widened or
    // narrowed, aiming zooming in from it; the gun's camera keeps its own angle, so the gun is not distorted
    if (!g_shown43 && BuildingWorldCamera()) {
        float s = app::FovScale();
        X86_MEMF32(matrix) /= s;
        X86_MEMF32(matrix + 0x14) /= s;
    }
    FreeLookProjection(base, matrix);  // freelook.cpp: the gun slid onto the aim under Free Look
    // ao.cpp: ambient occlusion armed with the world camera's finished projection; it goes in at the level's
    // see-through pass
    if (BuildingWorldCamera()) {
        if (uint32_t ao = app::Get().ambient_occlusion) {
            float m[16];
            for (uint32_t i = 0; i < 16; i++) m[i] = X86_MEMF32(matrix + i * 4);
            d3d::ArmOcclusion(m, ao == 2);
        }
    }
    static int logged = 0;
    if (gpu::screen2d::Tracing() || logged < 4) {
        logged++;
        LOGR("widescreen: projection %08X from %08X: m0 %.4f -> %.4f, m5 %.4f (shown 4:3 %d, wide %d)", matrix, from, m0,
             X86_MEMF32(matrix), X86_MEMF32(matrix + 0x14), int(g_shown43), int(app::Widescreen()));
    }
}
}  // namespace

// The camera's UpdateMatrices builds its perspective with one of two functions, each with this one caller. Both take
// the matrix in eax and return it there; M[0][0] = 1 / tan(half fov x), M[1][1] at +0x14. The world and the held
// weapon both come through, so both widen alike.
// 0x521A0 here (RS3 0x2C350; the same 797 bytes) (half fov, SizeX, SizeY on the stack, ret 0xC), from 0x1E51FD: the one play uses (measured 2026-12-08)
X86_EXTERN_FUNC(__imp__sub_000521A0);
X86_FUNC(sub_000521A0) {
    uint32_t matrix = ctx.eax, from = X86_MEM32(ctx.esp);
    __imp__sub_000521A0(ctx, base);
    Widen(base, matrix, from);
}

// 0x83C10 here (RS3 0x5D150) (two stack floats, ret 8), from 0x1E4B4A: not seen in play
X86_EXTERN_FUNC(__imp__sub_00083C10);
X86_FUNC(sub_00083C10) {
    uint32_t matrix = ctx.eax, from = X86_MEM32(ctx.esp);
    __imp__sub_00083C10(ctx, base);
    Widen(base, matrix, from);
}
