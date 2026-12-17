// The weapon's inertia from the keyboard and mouse (2026-12-06). The first person weapon leans with the stick: each
// frame 0x16F1F0 (the weapon's, thiscall, 1 argument, ret 4) moves its m_fSmoothJoyStrafe / Move / Turn / LookUp
// (+0x4E0 / 4 / 8 / C) 0.33 of the way toward the raw sticks, globals 0x4DF1E8 strafe, 0x4DF1EC move, 0x4DF1F0 turn,
// 0x4DF1F4 look up (-1..1, written at 0x16D45D; also read by script natives at 0x20EBE8 / 0x20ECD8). A controller's
// thumb moves gradually, so the weapon swings softly. The mouse turns the view directly (mouse.cpp), so the turn
// globals stayed 0: no lean when looking. The keys jump to their level at once, so the lean snapped.
// Here, while the keyboard and mouse are in use, those globals are given eased values for the length of the weapon's
// call only (put back after it, so nothing else sees them): the mouse's turn rate as a stick (1 = the controller's
// fastest turn: xboxdynamic.umd m_afRotationControlPoints[10] 320 deg/s x m_fXSensitivityMultiplier 0.70 across,
// m_fRotationControlPoint 160 x 0.60 up and down) and the keys' direction, eased like a thumb.
#include <algorithm>
#include <chrono>
#include <cmath>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"
#include "xdk/hle.h"

void KeyStick(float& strafe, float& move);  // movement.cpp: where the keys point the stick, 0 none

namespace {

// Black Arrow (2026-12-12): the raw sticks are the player's viewport's, +0x154 strafe, +0x158 move, +0x15C turn,
// +0x160 look up (0x1A7B00 = RS3 0x16F1F0 reads [viewports[controller +0x448]] +0x154..; RS3 had globals 0x4DF1E8..)
constexpr uint32_t kRawStrafe = 0x154;  // then move, turn, look up, from the viewport
uint32_t g_viewport = 0;                // the player's (mouse.cpp SwayViewport)
constexpr float kFullTurn = 320.0f * 0.70f, kFullLookUp = 160.0f * 0.60f;  // degrees a second at a full stick
constexpr float kLookEase = 0.15f, kMoveEase = 0.15f;                      // seconds (m_fSmoothingTime 0.15)

float g_yaw = 0, g_pitch = 0;      // rotation units the mouse turned since the last update
float g_values[4] = {};            // eased: strafe, move, turn, look up
bool g_active = false;             // the keyboard and mouse in use

}  // namespace

// mouse.cpp: the player's viewport, each update
void SwayViewport(uint32_t viewport) { g_viewport = viewport; }

// mouse.cpp: the units the mouse turned the view (yaw right +, pitch up +)
void SwayLook(int32_t yaw, int32_t pitch) {
    g_yaw += float(yaw);
    g_pitch += float(pitch);
}

// mouse.cpp: once each update of the player's viewport, in play
void SwayUpdate(bool play) {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last = Clock::now();
    Clock::time_point now = Clock::now();
    float dt = std::clamp(std::chrono::duration<float>(now - last).count(), 0.0005f, 0.1f);
    last = now;
    g_active = play && !input::UsingPad();
    float target[4] = {};
    if (g_active) {
        KeyStick(target[0], target[1]);
        target[2] = std::clamp(g_yaw * (360.0f / 65536.0f) / dt / kFullTurn, -1.0f, 1.0f);
        target[3] = std::clamp(g_pitch * (360.0f / 65536.0f) / dt / kFullLookUp, -1.0f, 1.0f);
    }
    g_yaw = g_pitch = 0;
    float move = 1.0f - std::exp(-dt / kMoveEase), look = 1.0f - std::exp(-dt / kLookEase);
    for (int i = 0; i < 4; i++) g_values[i] += (target[i] - g_values[i]) * (i < 2 ? move : look);
}

// The crosshair's size (2026-12-06): 0x16E860 (eax the weapon, edx the stick's owner) sets the weapon's +0x4A8 each
// frame from a byte at [edx+0x316], the stick's strength (0-255, 255 at the run threshold 0.90): under the dead zone
// the stationary size (+0x49C), up to ~0.82 a gentle slide to the walking size (+0x4A0), to 0.90 a steep one to the
// fast walking size (+0x4A4); stance and lean modifiers after (0x16E700). Measured: a controller's steps matched this
// within 0.001. The keys send the lowest step on every speed, so Space and walk drew the same circle (the user). For
// this call only the byte is scaled to the stick a thumb would hold for the key speed (movement.cpp KeyAim)
// Black Arrow (2026-12-12): 0x1A7170 (RS3 0x16E860), the stick byte at +0x31E (RS3 +0x316), the weapon's circle
// +0x4B4 from +0x4A8 / +0x4AC / +0x4B0 (RS3 +0x4A8 from +0x49C / +0x4A0 / +0x4A4)
constexpr uint32_t kStick = 0x31E, kCircle = 0x4B4;
bool KeyAim(float& want, float& sent);  // movement.cpp
float KeyAimShare();                    // movement.cpp

X86_EXTERN_FUNC(__imp__sub_001A7170);
namespace {
void CrosshairSize(X86Context& ctx, uint8_t* base) {
    float want = 0, sent = 0;
    uint32_t owner = ctx.edx;
    if (!g_active || !owner || !KeyAim(want, sent)) {
        __imp__sub_001A7170(ctx, base);
        return;
    }
    uint8_t had = X86_MEM8(owner + kStick);
    // a walking speed between: the game's circle for the slowest walk's stick (0.45) and for 250's (0.85), and this
    // speed's share between them (evenly by speed). Run twice: the call only sets the weapon's own sizes (+0x4A8..+0x4B0)
    float share = KeyAimShare();
    if (share > 0.0f && share < 1.0f) {
        uint32_t weapon = ctx.eax;
        auto size = [&](float stick, bool again) {
            X86_MEM8(owner + kStick) = uint8_t(std::min(255.0f, std::round(float(had) * stick / sent)));
            X86Context keep = ctx;
            __imp__sub_001A7170(ctx, base);
            if (again) ctx = keep;  // the first run undone (its ret); the second is the call's own
            return float(X86_MEMF32(weapon + kCircle));
        };
        float slowest = size(0.45f, true);
        float walk = size(0.85f, false);
        X86_MEMF32(weapon + kCircle) = slowest + (walk - slowest) * share;
        X86_MEM8(owner + kStick) = had;
        static float logged = -1;
        if (share != logged) {
            logged = share;
            LOGR("aim: walking share %.2f: circle %.4f (slowest %.4f, 250 %.4f)", share, slowest + (walk - slowest) * share, slowest, walk);
        }
        return;
    }
    X86_MEM8(owner + kStick) = uint8_t(std::min(255.0f, std::round(float(had) * want / sent)));
    static uint8_t logged_had = 0, logged_now = 0;
    if (had != logged_had || X86_MEM8(owner + kStick) != logged_now) {
        logged_had = had;
        logged_now = X86_MEM8(owner + kStick);
        LOGR("aim: stick strength %u -> %u (keys %.2f, sent %.2f)", had, logged_now, want, sent);
    }
    __imp__sub_001A7170(ctx, base);
    X86_MEM8(owner + kStick) = had;
}
}  // namespace

X86_FUNC(sub_001A7170) { CrosshairSize(ctx, base); }

X86_EXTERN_FUNC(__imp__sub_001A7B00);
X86_FUNC(sub_001A7B00) {
    if (!g_active || !g_viewport) {
        __imp__sub_001A7B00(ctx, base);
        return;
    }
    uint32_t had[4];
    for (int i = 0; i < 4; i++) {
        had[i] = X86_MEM32(g_viewport + kRawStrafe + 4 * i);
        X86_MEMF32(g_viewport + kRawStrafe + 4 * i) = g_values[i];
    }
    __imp__sub_001A7B00(ctx, base);
    for (int i = 0; i < 4; i++) X86_MEM32(g_viewport + kRawStrafe + 4 * i) = had[i];
}

// Auto-Aim off (the overlay, Settings::aim_assist; keyboard and mouse only, a controller as on the Xbox; user
// 2026-12-11). The player's shot passes the weapon's m_fAutoAimRadius (+0x4A8, the circle) to GetFiringDirection,
// whose UpdateReticule calls 0x1A6B20 (edi the controller, the radius on the stack): it clears m_targetedActor
// (+0x620) and sets it to the nearest enemy in a cone of that radius whose line trace is clear (pawns from the
// visibility list below); the shot then goes at their head. Off: a cone of 0 and the target cleared after. Zeroing
// the weapon's radius between frames instead missed a burst's first shot, fired before the frame's weapon update
// (measured). The HUD's circle is left as it is
X86_EXTERN_FUNC(__imp__sub_00222820);
X86_FUNC(sub_00222820) {
    uint32_t controller = ctx.edi;
    bool off = !app::Get().aim_assist && !input::UsingPad();
    if (off) X86_MEMF32(ctx.esp + 4) = 0.0f;
    __imp__sub_00222820(ctx, base);
    if (off) X86_MEM32(controller + 0x638) = 0;  // m_targetedActor (RS3 +0x620; cleared at 0x222849 here)
    static uint32_t last = 0;  // logged as it changes (to 40): the lock seen working
    static int logged = 0;
    uint32_t target = X86_MEM32(controller + 0x638);
    if (target != last && logged < 40) {
        logged++;
        LOGR("rs3ba: auto-aim target %08X (%s, Auto-Aim %s)", target, input::UsingPad() ? "pad" : "keys",
             app::Get().aim_assist ? "on" : "off");
    }
    last = target;
}

// Auto-aim's target list, Rainbow Six 3's fixes at Black Arrow's addresses (2026-12-13; RS3 HANDOFF "Auto-Aim
// option", tests 3..10). The lock 0x222820 aims only at pawns in a seen list, filled by the visibility pass
// 0x3383F0 (a virtual: vtable 0x517338; args the view's object, then the level; ret 8) from the tests queued while
// drawing ([view+0x1D8] entries {actor, kind byte +4, index byte +5}, count +0x1DC). Unlike Rainbow Six 3 the lists
// sit on the view's object: kind 0 (pawns, more than 8 pixels) -> [view+0x1BC] (count +0x1C0, the lock's list, read
// at 0x2229B0), kind 1 (the enemy by the crosshair) -> [view+0x1CC..0x1D4], kind 2 (more than 128 pixels) ->
// [level+0x7AA4] (count +0x7AA8). Two XDK functions, unnamed so their originals run, kept it empty:
// - 0x459920, D3DDevice_GetVisibilityTestResult (index, &pixels, &time; ret 0x0C): no GPU writes its report slot,
//   so it answers TESTINCOMPLETE for ever. From the pass (return 0x338492, esi the entry) a kind-0 test is answered
//   64 pixels (a pawn is queued only when drawn; the lock's own line trace still turns down one behind a wall).
// - 0x4605B0, D3DDevice_InsertCallback (type, callback, context): queued at 0x33EFAB for 0x336ED0 with the view's
//   index [view+0x320]; that callback sets the pass's flag [index*4+0x5A6BD0] when the frame counters [0x5A7A00] and
//   [0x5A784C] agree. Run at once here (the draws before it are done on this side already).
X86_EXTERN_FUNC(__imp__sub_00459920);
X86_FUNC(sub_00459920) {
    uint32_t from = X86_MEM32(ctx.esp), index = X86_MEM32(ctx.esp + 4);
    uint32_t pixels = X86_MEM32(ctx.esp + 8), time = X86_MEM32(ctx.esp + 12);
    if (from != 0x338492 || !pixels || X86_MEM8(ctx.esi + 4) != 0) return __imp__sub_00459920(ctx, base);
    X86_MEM32(pixels) = 64;
    if (time) {
        X86_MEM32(time) = 0;
        X86_MEM32(time + 4) = 0;
    }
    static bool told = false;
    if (!told) {
        told = true;
        LOGR("aim: pawn visibility test %u answered (pawn %08X)", index, X86_MEM32(ctx.esi));
    }
    ctx.eax = 0;
    ctx.esp += 16;  // return address and three arguments
}

X86_EXTERN_FUNC(__imp__sub_004605B0);
X86_EXTERN_FUNC(sub_00336ED0);
X86_FUNC(sub_004605B0) {
    uint32_t callback = X86_MEM32(ctx.esp + 8), context = X86_MEM32(ctx.esp + 12);
    __imp__sub_004605B0(ctx, base);
    if (callback != 0x336ED0) return;
    uint32_t eax = ctx.eax;
    X86_PUSH32(context);
    X86_PUSH32(0);  // its return address, popped by its ret
    sub_00336ED0(ctx, base);
    ctx.esp += 4;
    ctx.eax = eax;
    static bool told = false;
    if (!told) {
        told = true;
        LOGR("aim: visibility tests' callback run (index %u, flag %u)", context,
             context < 64 ? X86_MEM32(0x5A6BD0 + context * 4) : 0);
    }
}

// With the keyboard and mouse only the shot's lock is kept (RS3 tests 7..10, user: "why can't off be truly off"):
// the enemy by the crosshair (kind 1, the stick's strafe stickiness in Rainbow Six 3) is emptied after the pass, and
// Auto-Aim off also empties the seen pawns (the lock, the stick's friction) and the kind-2 list: the game as before
// these fixes. A controller keeps all of it, as on the Xbox
X86_EXTERN_FUNC(__imp__sub_003383F0);
X86_FUNC(sub_003383F0) {
    uint32_t view = X86_MEM32(ctx.esp + 4), level = X86_MEM32(ctx.esp + 8);
    __imp__sub_003383F0(ctx, base);
    if (!view || input::UsingPad()) return;
    X86_MEM32(view + 0x1CC) = 0;
    if (!app::Get().aim_assist) {
        X86_MEM32(view + 0x1C0) = 0;
        if (level) X86_MEM32(level + 0x7AA8) = 0;
    }
}
