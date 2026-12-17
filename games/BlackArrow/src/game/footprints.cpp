// Marks kept longer: footprints, bullet holes, blood, grenade marks (2026-12-11). Measured: each kind is an
// R6DecalGroup of R6Decal projectors (the decal manager's groups, m_Type +0x308: 0 footsteps 32, 1 bullet holes 32,
// 2 blood splats 16, 3 blood pools 8, 4 grenade marks 8), a ring of m_MaxSize (+0x30C) decals spawned once by the
// group's activation (0x2C3040 here, RS3 0x248FE0; spawning while its m_Decals +0x318 count +0x31C is 0) and reused oldest first by
// AddDecal (0x248B60: m_Decals[m_iDecalPos +0x310], the position wrapping at m_MaxSize). No timer: the game's 32
// footsteps went round every ~4 s with the team walking (user). A bigger m_MaxSize before the activation spawns more:
// the Graphics settings (GameInfo::values 0-3: Original, 4x, 16x, 64x; footsteps at 512 and 2048 kept the frame rate,
// user).
#include <cstdint>

#include "app/app.h"
#include "core/log.h"
#include "xdk/hle.h"

namespace {
// Black Arrow (2026-12-12): 8 further than RS3 (0x2C3040 reads the count at +0x324, the size at +0x314)
constexpr uint32_t kType = 0x310, kMaxSize = 0x314, kDecalCount = 0x324;
constexpr uint32_t kDecalScale[] = {1, 4, 16, 64};
// each group type's setting (game_info.cpp values): footsteps, bullet holes, blood splats and pools, grenade marks
constexpr int kSetting[] = {0, 1, 2, 2, 3};
}  // namespace

X86_EXTERN_FUNC(__imp__sub_002C3040);  // R6DecalGroup activation: spawns its decals
X86_FUNC(sub_002C3040) {
    uint32_t group = X86_MEM32(ctx.esp + 4);
    uint32_t type = group ? X86_MEM8(group + kType) : ~0u;
    if (type < 5 && X86_MEM32(group + kDecalCount) == 0) {
        int32_t was = int32_t(X86_MEM32(group + kMaxSize));
        int step = int(app::Value(size_t(kSetting[type])));
        uint32_t scale = kDecalScale[step < 0 ? 0 : step > 3 ? 3 : step];
        if (was > 0 && scale > 1) X86_MEM32(group + kMaxSize) = uint32_t(was) * scale;
        LOGR("rs3ba: decals: group type %u ring %d, now %d", type, was, int32_t(X86_MEM32(group + kMaxSize)));
    }
    __imp__sub_002C3040(ctx, base);
}
