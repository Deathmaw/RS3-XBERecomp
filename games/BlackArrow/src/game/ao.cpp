// Ambient occlusion's place in Rainbow Six 3's frame (measured 2026-12-11: F9 traces with the level renderer's calls
// marked, a smoky mission; HANDOFF "How the frame is drawn"). The level renderer 0x34C7D0 (FLevelSceneNode::Render)
// draws the sky (itself, nested, from 0x34CB96), the BSP zones (0x315610 from 0x34DF56: each surface then its
// lightmap multiplied over it), the solid actors (0x34C250 from 0x34DF7B and 0x34DFEC), then the see-through pass:
// projectors (0x34A4E0 from 0x34EBF9) and the sorted translucent actors (0x34C250 from 0x34ECCB: glass, smoke, the
// rest). The gun follows with its own camera, then the HUD and the glow targets.
// So AO goes in at the first call of the see-through pass, from the finished depth of the solid world, laid straight
// over the scene: everything see-through is drawn over it afterwards, so it never shows through smoke or glass, and
// the gun is drawn later still. WorldBegin / WorldEnd around the outer renderer keep the SDK's draw pattern rules out
// of it (the world's own lightmap blends drawn in place); WorldEnd runs AO if a frame has no see-through pass.
// Black Arrow (2026-12-12): the level renderer 0x3C1FA0 (called at 0x2663ED as RS3's at 0x1EC26D), projectors
// 0x3BFCD0 (RS3 0x34A4E0) from 0x3C42E9, actor lists 0x3C1A20 (RS3 0x34C250) from 0x3C377B / 0x3C37F1 (solid) and
// 0x3C43A4 (the sorted translucent ones). RS3's notes above.
#include "app/app.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

void SlotHideWheel(uint8_t* base);  // inventory.cpp: a slot key's wheel kept hidden (after Tick, before the HUD)

namespace {
int g_depth = 0;              // level renderers running (the sky's runs inside the world's)
uint32_t g_placed = ~0u;      // the frame AO went in

// a call into the see-through pass from the outer level renderer: AO before its first draw
void SeeThrough(uint32_t from) {
    if (g_depth != 1 || (from != 0x3C42EE && from != 0x3C43A9)) return;
    uint32_t frame = d3d::Presents();
    if (frame == g_placed) return;
    g_placed = frame;
    d3d::TraceMark("ao");
    d3d::OcclusionBegin();
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_003C1FA0);
X86_FUNC(sub_003C1FA0) {
    bool outer = g_depth++ == 0;
    if (outer) SlotHideWheel(base);
    if (outer) d3d::WorldBegin();
    __imp__sub_003C1FA0(ctx, base);
    g_depth--;
    if (outer) d3d::WorldEnd();
}

X86_EXTERN_FUNC(__imp__sub_003BFCD0);  // projectors
X86_FUNC(sub_003BFCD0) {
    SeeThrough(X86_MEM32(ctx.esp));
    __imp__sub_003BFCD0(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_003C1A20);  // an actor list (solid, or the sorted translucent ones)
X86_FUNC(sub_003C1A20) {
    SeeThrough(X86_MEM32(ctx.esp));
    __imp__sub_003C1A20(ctx, base);
}
