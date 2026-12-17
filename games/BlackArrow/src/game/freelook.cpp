// Free Look (2026-12-10), after AARoaS's (optional\mouse.cpp FreeLookCamera): held (key action "Free Look", Alt), the
// mouse turns the camera alone; the aim (the controller's Rotation), the body and where they walk stay. Let go, the
// view eases back to the aim. The game has no such thing.
//
// The offset goes onto the camera node as UpdateMatrices (0x25EF50 here, RS3 0x1E4DD0, the node fields the same; thiscall, the node in ecx) builds its matrices:
// it reads the node's ViewRotation at +0x1D0 (Pitch, Yaw, Roll, 65536ths of a turn) and FOV at +0x1DC (degrees),
// AARoaS's FCameraSceneNode 0x10 lower. The frame's first node is the world's; any later one (the held weapon's own
// camera, if the game has one: logged below) turns so the gun moves across the screen as the world does.
#include <algorithm>
#include <cmath>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <array>
#include <mutex>
#include <string>
#include <vector>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/screen2d.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"

namespace {
constexpr uint32_t kNodeRotation = 0x1D0, kNodeFov = 0x1DC, kNodeProjection = 0x90;
constexpr float kFreeYaw = 18000, kFreePitch = 11000;  // the most, Rotation units (99 and 60 degrees)
constexpr float kFreeEase = 0.045f;                     // seconds: the offset's time constant going back
constexpr float kUnitToRadian = 3.14159265f / 32768.0f;
// the share of Free Look's turn the gun's camera takes, across and up/down: all of it (the first way; the user's
// choice after trying a slide and halves, 2026-12-10: turned looked best, its ultrawide stretch eased by Field of View).
// What remains slid is only the difference between the two lenses (the Field of View setting), so the gun stays on aim
constexpr float kGunTurn = 1.0f;

constexpr float kGunPitch = 1.0f;

float g_yaw = 0, g_pitch = 0;
bool g_held = false;
bool g_weapon_building = false;  // UpdateMatrices runs for a later camera of the frame (the gun's)
bool g_world_building = false;   // UpdateMatrices runs for the frame's first camera (the world's)
uint32_t g_frame = ~0u;
int g_nodes = 0;          // UpdateMatrices calls this frame
float g_world_fov = 0;
// the aim and the turned view this frame (radians), and the aim's point on screen for the crosshair (clip space)
float g_aim_pitch = 0, g_aim_yaw = 0, g_view_pitch = 0, g_view_yaw = 0;
float g_gun_pitch = 0, g_gun_yaw = 0;  // the gun's camera, turned kGunTurn of the way
std::atomic<bool> g_cross_on{false};
std::atomic<float> g_cross_x{0}, g_cross_y{0};

// the aim's point on screen (clip space) seen from a camera at view pitch, yaw (radians): its direction in the
// camera's axes (Unreal: x forward, y right, z up; yaw turns right, pitch up) through M[0][0], M[1][1]
bool AimOnScreen(float view_pitch, float view_yaw, float m00, float m11, float& x, float& y) {
    auto dir = [](float pitch, float yaw, float v[3]) {
        v[0] = std::cos(pitch) * std::cos(yaw);
        v[1] = std::cos(pitch) * std::sin(yaw);
        v[2] = std::sin(pitch);
    };
    float d[3], f[3];
    dir(g_aim_pitch, g_aim_yaw, d);
    dir(view_pitch, view_yaw, f);
    float sp = std::sin(view_pitch), cp = std::cos(view_pitch), sy = std::sin(view_yaw), cy = std::cos(view_yaw);
    float z = d[0] * f[0] + d[1] * f[1] + d[2] * f[2];
    float rx = d[0] * -sy + d[1] * cy;
    float uy = d[0] * -sp * cy + d[1] * -sp * sy + d[2] * cp;
    if (m00 <= 0 || m00 >= 100 || m11 <= 0 || m11 >= 100) return false;
    // the aim beside or behind the camera (a turn past about 90 degrees): kept off the screen on its side, with the
    // crosshair and the gun (as nothing, both came back to the middle; user, 2026-12-10)
    z = std::max(z, 0.05f);
    x = std::clamp(rx / z * m00, -3.0f, 3.0f);
    y = std::clamp(uy / z * m11, -3.0f, 3.0f);
    return true;
}

void Ease() {
    using Clock = std::chrono::steady_clock;
    static Clock::time_point last{};
    Clock::time_point now = Clock::now();
    float dt = last != Clock::time_point{} ? std::chrono::duration<float>(now - last).count() : 0.0f;
    last = now;
    float k = std::exp(-std::min(dt, 0.1f) / kFreeEase);
    g_yaw *= k;
    g_pitch *= k;
    if (std::abs(g_yaw) < 8 && std::abs(g_pitch) < 8) {
        g_yaw = g_pitch = 0;
        last = Clock::time_point{};
    }
}
}  // namespace
// mouse.cpp, each frame: Free Look held, in play (not a menu, a cutscene or a ladder)
// the scope's picture (overlays.cpp's ceb1900a228b2a76) drawn this frame or the last few: Free Look is off behind a
// scope, not with a pistol's plain zoom (user, 2026-12-10). Noted by CrosshairShift, which sees the HUD's 2D draws
std::atomic<uint32_t> g_scope_frame{0};
bool ScopeUp() {
    uint32_t seen = g_scope_frame.load();
    return seen && d3d::Presents() - seen <= 3;
}

// mouse.cpp, each frame: Free Look held, in play (not a menu, a cutscene, a ladder or behind a scope)
void FreeLookHeld(bool held) {
    held = held && !ScopeUp();
    if (held != g_held) LOGR("freelook: %s", held ? "held" : "let go");
    g_held = held;
}

// mouse.cpp: the mouse's turn this frame (Rotation units). True when Free Look took it
bool FreeLookTurn(int32_t yaw, int32_t pitch) {
    if (!g_held) return false;
    g_yaw = std::clamp(g_yaw + float(yaw), -kFreeYaw, kFreeYaw);
    g_pitch = std::clamp(g_pitch + float(pitch), -kFreePitch, kFreePitch);
    return true;
}

// Split screen: the player views, from the viewport set when each camera is set up (player 1's first), for drawing on
// the keyboard player's view (firemode.cpp). Published at the next frame's first camera
std::mutex g_views_lock;
std::vector<std::array<uint32_t, 4>> g_views;  // guest pixels x, y, w, h; one per player (consecutive repeats merged)
void NoteCameraViewport(bool first) {
    static std::vector<std::array<uint32_t, 4>> seen;
    if (first) {
        std::lock_guard l(g_views_lock);
        g_views = seen;
        seen.clear();
    }
    std::array<uint32_t, 4> v;
    d3d::CurrentViewport(v.data());
    if (seen.empty() || seen.back() != v) seen.push_back(v);
}

// firemode.cpp: the keyboard player's view in guest pixels, false when the frame is one view
bool KeyboardView(float r[4]) {
    std::lock_guard l(g_views_lock);
    if (g_views.size() < 2) return false;
    // the game draws the views last player first (log: the bottom half, player 2's, came first; the fire mode text went
    // to player 2's view, user, 2026-12-14)
    int k = std::max(input::KeyboardPort(), 0);
    if (k >= int(g_views.size())) k = 0;
    k = int(g_views.size()) - 1 - k;
    for (int i = 0; i < 4; i++) r[i] = float(g_views[size_t(k)][size_t(i)]);
    return true;
}
bool SplitScreen() {
    std::lock_guard l(g_views_lock);
    return g_views.size() > 1;
}

X86_EXTERN_FUNC(__imp__sub_0025EF50);
X86_FUNC(sub_0025EF50) {
    uint32_t node = ctx.ecx;
    uint32_t frame = d3d::Presents();
    bool world = frame != g_frame;
    NoteCameraViewport(world);
    d3d::TraceMark(world ? "world camera" : "camera");  // F9: where each camera is set up among the draws
    if (world) {
        // measured once per change: how many cameras a frame builds, and the world's FOV against the last one's
        static int was = -1;
        if (g_frame != ~0u && g_nodes != was) {
            LOGR("freelook: %d camera(s) a frame", g_nodes);
            was = g_nodes;
        }
        g_frame = frame;
        g_nodes = 0;
        g_world_fov = X86_MEMF32(node + kNodeFov);
        if (!g_held && (g_yaw || g_pitch)) Ease();
    }
    g_nodes++;
    g_nodes++;
    // The gun's camera (a later one) turns part of the way, kGunTurn of the view's turn, and its picture slides the
    // rest, onto the aim's point (the crosshair's), through its projection (FreeLookProjection, from widescreen.cpp).
    // Turned all the way the gun went toward the wide frame's edge and stretched there with the world (badly at 32:9);
    // slid all the way it kept its shape but looked small and swam against the stretched world. Half of each: the
    // user's choice (2026-12-10)
    g_weapon_building = !world;
    g_world_building = world;
    if (g_yaw || g_pitch) {
        float yaw = g_yaw * (world ? 1.0f : kGunTurn), pitch = g_pitch * (world ? 1.0f : kGunPitch);
        // pitch kept within a little of straight up and down, as the mouse's own turn
        int32_t p = int16_t(X86_MEM32(node + kNodeRotation)), q = std::clamp(p + int32_t(pitch), -16000, 16000);
        X86_MEM32(node + kNodeRotation) = X86_MEM32(node + kNodeRotation) + uint32_t(q - p);
        X86_MEM32(node + kNodeRotation + 4) = X86_MEM32(node + kNodeRotation + 4) + uint32_t(int32_t(yaw));
        float view_yaw = float(int32_t(X86_MEM32(node + kNodeRotation + 4))) * kUnitToRadian;
        if (world) {
            g_aim_pitch = float(p) * kUnitToRadian;
            g_aim_yaw = view_yaw - yaw * kUnitToRadian;
            g_view_pitch = float(q) * kUnitToRadian;
            g_view_yaw = view_yaw;
        } else {
            g_gun_pitch = float(q) * kUnitToRadian;
            g_gun_yaw = view_yaw;
        }
    } else if (world) {
        g_cross_on.store(false);
    }
    __imp__sub_0025EF50(ctx, base);
    g_weapon_building = false;
    g_world_building = false;
    if (world && (g_yaw || g_pitch)) {
        // the crosshair: the aim's point in the world's picture, through the projection just built (node +0x90,
        // M[0][0] at +0, M[1][1] at +0x14, widened already)
        float x, y;
        bool ok = AimOnScreen(g_view_pitch, g_view_yaw, X86_MEMF32(node + kNodeProjection),
                              X86_MEMF32(node + kNodeProjection + 0x14), x, y);
        if (ok) {
            g_cross_x.store(x);
            g_cross_y.store(y);
        }
        g_cross_on.store(ok);
    }
}

// GameInfo::canvas_shift (game_info.cpp): the crosshair's circle and dot (measured, F9 2d trace 2026-12-10) moved onto
// the aim while the view is turned from it. box: the draw's clip box before placing
bool CrosshairShift(uint64_t texture, const float box[4], float* dx, float* dy) {
    if (texture == 0xceb1900a228b2a76ull) {
        if (!g_scope_frame.exchange(d3d::Presents())) LOGR("freelook: scope seen (Free Look off behind it)");
        return false;
    }
    if (texture != 0x07c40cd35d2f1bb3ull && texture != 0x9f447de382becdb0ull) return false;
    // Black Arrow's spread dots (the dot texture, 3x3 canvas pixels each) are drawn with their top-left corner on the
    // point, so the four sat off the circle's middle (F9 2d trace and user screenshots, 2026-12-12); a fixed half-dot
    // move left them uneven at some sizes. Each is anchored to the middle dot instead (the user's idea, 2026-12-12):
    // its distance out read from the edge nearest the middle's line (the game's point), its middle set at that
    // distance straight out from the middle dot's, on its own axis. The middle dot (the same texture, drawn centred)
    // is told by its size and gives the anchor. (x moves through the 4:3 HUD's narrowing)
    static float cx = 319.5f / 320.0f - 1.0f, cy = 1.0f - 239.5f / 240.0f;  // the middle dot's middle, clip space
    static float g_ring_x = 0, g_ring_y = 0;  // the ring's move onto the dot's snapped middle (below)
    float hx = 0, hy = 0;
    const bool known = box[2] > box[0];
    const float mx = (box[0] + box[2]) * 0.5f, my = (box[1] + box[3]) * 0.5f;
    if (texture == 0x9f447de382becdb0ull && known) {
        if ((box[2] - box[0]) * 320 > 3.5f) {  // the middle dot: 4 canvas pixels, the spread dots 3 (told by place, the
            // spread dots near the middle when walking or running passed as it, unmoved, and moved the anchor; log)
            cx = mx, cy = my;
            // where the dot lands in host pixels: a filled square covers the pixels whose centres it holds, so at each
            // render scale its edges snap differently, up to a pixel off the true middle (user crops at 50, 100, 200%,
            // 2026-12-14: the ring right and down of the dot at 100%). The ring (lines drawn as smooth strips) follows the
            // dot's snapped middle instead of the true one: its move, in clip units after the narrowing, for the next ring
            // anti-aliased (MSAA) the dot is drawn at its true place, its edges blended, not snapped: the ring stays (Black
            // Arrow's 8x: half a pixel off at 100% from a snap that never happened; host size F3, 2026-12-14)
            float W, H;
            if (gpu::screen2d::HostSamples() > 1) {
                g_ring_x = g_ring_y = 0;
            } else if (gpu::screen2d::HostTarget(W, H)) {
                const float k = app::Widescreen() ? app::Narrow() : 1.0f;
                const float sx = g_cross_on.load() ? g_cross_x.load() : 0, sy = g_cross_on.load() ? g_cross_y.load() : 0;
                auto snap = [](float a, float b) {  // host edges a < b: the covered pixels' middle less the true one
                    float first = std::ceil(a - 0.5f), past = std::ceil(b - 0.5f);
                    return (first + past) * 0.5f - (a + b) * 0.5f;
                };
                float l = ((k * box[0] + sx) + 1) * 0.5f * W, r = ((k * box[2] + sx) + 1) * 0.5f * W;
                float t = (1 - (box[3] + sy)) * 0.5f * H, b = (1 - (box[1] + sy)) * 0.5f * H;
                g_ring_x = snap(l, r) * 2 / W, g_ring_y = -snap(t, b) * 2 / H;
            }
        } else {
            float tx, ty;  // where its middle belongs
            if (std::fabs(mx - cx) >= std::fabs(my - cy)) {  // left or right of the middle
                float r = std::fabs(box[0] - cx);
                tx = cx + (mx > cx ? r : -r), ty = cy;
            } else {  // above or below: the top edge (y up) is the game's point
                float r = std::fabs(box[3] - cy);
                tx = cx, ty = cy + (my > cy ? r : -r);
            }
            hx = (tx - mx) * (app::Widescreen() ? app::Narrow() : 1.0f);
            hy = ty - my;
        }
    }
    if (texture == 0x07c40cd35d2f1bb3ull) hx = g_ring_x, hy = g_ring_y;  // the ring onto the dot's drawn middle
    const bool on = g_cross_on.load();
    if (!on && hx == 0 && hy == 0) return false;
    *dx = (on ? g_cross_x.load() : 0) + hx;
    *dy = (on ? g_cross_y.load() : 0) + hy;
    return true;
}

// widescreen.cpp: a projection just built (matrix in guest memory, row vectors, M[r][3] at +r*0x10+0xC). The gun's,
// while the view is turned: slid on screen (x' = x + dx w) so the aim's point in its own turned picture lands on the
// crosshair
void FreeLookProjection(uint8_t* base, uint32_t matrix) {
    if (!g_weapon_building || !g_cross_on.load()) return;
    float gx, gy;
    if (!AimOnScreen(g_gun_pitch, g_gun_yaw, X86_MEMF32(matrix), X86_MEMF32(matrix + 0x14), gx, gy)) return;
    float dx = g_cross_x.load() - gx, dy = g_cross_y.load() - gy;
    for (uint32_t r = 0; r < 4; r++) {
        float w = X86_MEMF32(matrix + r * 0x10 + 0xC);
        X86_MEMF32(matrix + r * 0x10) += dx * w;
        X86_MEMF32(matrix + r * 0x10 + 4) += dy * w;
    }
}

// widescreen.cpp: the projection being built is the world camera's (the Field of View setting applies to it alone)
bool BuildingWorldCamera() { return g_world_building; }
