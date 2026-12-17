// The inventory with the keyboard and mouse (2026-12-11). On the controller X (Reload) held opens it and a D-pad
// direction picks at once (the game lights that segment only while it is pressed). From the keyboard R held 300 ms
// opens it and the mouse points (GameInfo::radial_menu_dpad); the pick waits for R's release
// (radial_pick_on_release: the runtime sends the direction then), and meanwhile the game's own lit segment is drawn on
// the segment pointed at, added to the wheel's draw (GameInfo::extra_2d).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>

#include "core/input.h"
#include "core/log.h"
#include "xdk/hle.h"

void FireModeUi(double fps);  // firemode.cpp

namespace {
// The wheel's draw (measured 2026-12-12, the "rs3ba: wheel draw" log): a triangle list of x, y, z (canvas pixels,
// 640 x 480), a colour, u, v, 24 bytes a vertex; four mirrored quarters of texture 2e7cefbe3310b822 (u 0.3086..0.5996,
// v 0.2715..0.5625) in 171..469 x 91..389, and with a D-pad direction pressed 12 more: the lit segment, two mirrored
// quads. The wheel is not the same turned (top and bottom sit nearer the centre) and the top and side segments have
// their own art: both measured as the game draws them for a pick, the bottom and left their mirror images
struct LitVertex {
    float x, y, u, v;
};
constexpr LitVertex kLitTop[12] = {  // 241..398 x 126..215, u 0.7773..0.8535, v 0.5859..0.6719
    {241, 126, 0.777344f, 0.585938f}, {320, 126, 0.853516f, 0.585938f}, {320, 215, 0.853516f, 0.671875f},
    {241, 126, 0.777344f, 0.585938f}, {320, 215, 0.853516f, 0.671875f}, {241, 215, 0.777344f, 0.671875f},
    {320, 126, 0.853516f, 0.585938f}, {398, 126, 0.777344f, 0.585938f}, {398, 215, 0.777344f, 0.671875f},
    {320, 126, 0.853516f, 0.585938f}, {398, 215, 0.777344f, 0.671875f}, {320, 215, 0.853516f, 0.671875f}};
constexpr LitVertex kLitRight[12] = {  // 356..460 x 159..320, u 0.8574..0.9590, v 0.5898..0.6680
    {356, 159, 0.958984f, 0.589844f}, {460, 159, 0.857422f, 0.589844f}, {460, 240, 0.857422f, 0.667969f},
    {356, 159, 0.958984f, 0.589844f}, {460, 240, 0.857422f, 0.667969f}, {356, 240, 0.958984f, 0.667969f},
    {356, 239, 0.958984f, 0.667969f}, {460, 239, 0.857422f, 0.667969f}, {460, 320, 0.857422f, 0.589844f},
    {356, 239, 0.958984f, 0.667969f}, {460, 320, 0.857422f, 0.589844f}, {356, 320, 0.958984f, 0.589844f}};
constexpr float kCentreX = 320, kCentreY = 240;
// when the wheel was last drawn (steady clock, ms; its draw is seen in InventoryExtra2d)
std::atomic<int64_t> g_wheel_ms{-1000000};
int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

// Black Arrow's wheel (2026-12-12): another texture (2e7cefbe3310b822, a shared HUD sheet) and shape, the same place:
// 171..469 x 91..389 on the canvas (F9). Known by that box
bool IsWheel(const uint8_t* v, uint32_t count, uint32_t stride) {
    if (stride != 24 || count < 12 || count > 96) return false;
    float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
    for (uint32_t i = 0; i < count; i++) {
        float f[2];
        std::memcpy(f, v + i * stride, sizeof f);
        x0 = f[0] < x0 ? f[0] : x0, y0 = f[1] < y0 ? f[1] : y0;
        x1 = f[0] > x1 ? f[0] : x1, y1 = f[1] > y1 ? f[1] : y1;
    }
    if (x0 < 165 || x0 > 177 || y0 < 85 || y0 > 97 || x1 < 463 || x1 > 475 || y1 < 383 || y1 > 395) return false;
    return true;
}
}  // namespace

// GameInfo::radial_menu_shown: the wheel drawn within the last 100 ms (the mouse points it, and a slot key picks once
// it is up)
bool InventoryShown() { return NowMs() - g_wheel_ms.load() < 100; }

// GameInfo::extra_2d: on the wheel's draw, the lit segment where the mouse points (the top one, or the right, mirrored for down and left)
uint32_t InventoryExtra2d(const uint8_t* vertices, uint32_t count, uint32_t stride, uint8_t* out, uint32_t max) {
    if (!IsWheel(vertices, count, stride)) return 0;
    g_wheel_ms = NowMs();
    uint16_t dir = input::RadialDirection();
    if (!dir || max < 12) return 0;
    for (int i = 0; i < 12; i++) {
        const LitVertex& l = (dir == 4 || dir == 8) ? kLitRight[i] : kLitTop[i];
        float x = l.x, y = l.y;
        if (dir == 2) y = 2 * kCentreY - y;       // down: the top mirrored
        else if (dir == 4) x = 2 * kCentreX - x;  // left: the right mirrored
        uint8_t* o = out + i * stride;
        std::memcpy(o, vertices, stride);  // z and the colour as the wheel's own
        float f[2] = {x, y};
        std::memcpy(o, f, 8);
        float uv[2] = {l.u, l.v};
        std::memcpy(o + 16, uv, 8);
    }
    return 12;
}

// Reload (game_info.cpp action 12, R): a short X press as R goes down, however long it is held. The wheel opens only
// for X held 0.3 s, so R reloads and never opens it; the Inventory key (middle mouse) opens it (user, 2026-12-11)
void ReloadPad(input::Pad& p) {
    constexpr int64_t kPressMs = 60;
    static bool was = false;
    static int64_t until = 0;
    bool now = input::ActionHeld(12);
    if (now && !was) until = NowMs() + kPressMs;
    was = now;
    if (NowMs() < until) p.analog[2] = 0xFF;
}

// Slot keys 1-4 (game_info.cpp actions 13-16; user, 2026-12-11): the wheel's order from the top, as the loadout screen
// lists it: 1 the primary (up), 2 the secondary (right), 3 the first gadget (down), 4 the second (left). There is no
// pick without the wheel (its script's ItemClicked -> SwitchWeapon), so a key drives it as the controller would: X
// pressed with its timer cut (mouse.cpp, as the Inventory key), and once the wheel is drawn that slot's D-pad way
// pressed kPickMs (a pressed way picks at once), then both let go. Given up after kGiveUpMs (a reload under way, the
// game refusing the press)
std::atomic<int> g_slot{-1};          // the slot being picked (0-3), -1 none
std::atomic<bool> g_slot_open{false};  // the wheel opened (hidden) for it
uint32_t g_inventory = 0, g_show_at = 0, g_show_mask = 0;  // the wheel object and its m_bShowMenu bit (mouse.cpp)
bool SlotPicking() { return g_slot >= 0; }
void SlotWheel(uint32_t inventory, uint32_t show_at, uint32_t show_mask) {
    g_inventory = inventory, g_show_at = show_at, g_show_mask = show_mask;
}
// from the level renderer (ao.cpp): after the game's Tick has opened the wheel, before the HUD draws it. A slot key's
// wheel is never shown (user, 2026-12-11: it popped up): its PostRender draws only with m_bShowMenu, cleared here,
// while the D-pad pick needs only the controller's m_bMenuDisplayed, left set. Letting go of X closes it as usual
void SlotHideWheel(uint8_t* base) {
    if (g_slot < 0 || !g_inventory || !g_show_mask) return;
    uint32_t word = X86_MEM32(g_inventory + g_show_at);
    if (!(word & g_show_mask)) return;
    X86_MEM32(g_inventory + g_show_at) = word & ~g_show_mask;
    g_slot_open = true;
}
void SlotPad(input::Pad& p) {
    constexpr int64_t kPickMs = 60, kGiveUpMs = 500;
    constexpr uint16_t kWay[4] = {1, 8, 2, 4};  // up, right, down, left (Pad::buttons bits)
    static bool was[4] = {};
    static int64_t start = 0, pick_until = 0;
    int64_t now = NowMs();
    for (int k = 0; k < 4; k++) {
        bool held = input::ActionHeld(uint8_t(13 + k));
        if (held && !was[k] && g_slot < 0 && !input::RadialActionHeld()) {
            g_slot_open = false;
            g_slot = k;
            start = now;
            pick_until = 0;
        }
        was[k] = held;
    }
    if (g_slot < 0) return;
    if (now - start > kGiveUpMs) {
        LOGR("rs3ba: slot %d: the wheel did not open, given up", g_slot.load() + 1);
        g_slot = -1;
        return;
    }
    if (!pick_until && g_slot_open) pick_until = now + kPickMs;  // opened (and hidden): that way
    if (pick_until && now >= pick_until) {  // picked: both let go
        static int told = 0;
        if (told++ < 8) LOGR("rs3ba: slot %d picked (%lld ms)", g_slot.load() + 1, (long long)(now - start));
        g_slot = -1;
        return;
    }
    p.analog[2] = 0xFF;
    if (pick_until) p.buttons |= kWay[g_slot.load()];
}

// GameInfo::ui: each frame inside the ImGui frame
void GameUi(double fps) { FireModeUi(fps); }

// The command menu (Action held, the same wheel drawn): right click toggles Clear there (user, 2026-12-11), as left
// click (Fire, the right trigger) toggles Zulu. Its script takes the left trigger (IK_Joy7) for Toggle Clear; the
// right click is Zoom (the right thumb), so while A is held with the wheel up its press goes to the left trigger
void CommandPad(input::Pad& p) {
    constexpr uint16_t kRightThumb = 0x80;
    if (!p.analog[0] || !InventoryShown() || !(p.buttons & kRightThumb)) return;
    p.buttons &= uint16_t(~kRightThumb);
    p.analog[6] = 0xFF;
}
