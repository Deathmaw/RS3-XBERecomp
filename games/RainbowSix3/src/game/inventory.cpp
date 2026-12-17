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
// The wheel's draw (measured with F9, 2026-12-11): a triangle list of x, y, z (canvas pixels, 640 x 480), a colour,
// u, v, 24 bytes a vertex; four mirrored quarters of texture 04c7a92180d06bc2 (the first vertex 171,91 at u 0.3066,
// v 0.2715), and with a D-pad direction pressed 12 more: the lit segment, two mirrored quads of the texture's
// u 0.8164..1, v 0.3984..0.6543. For the top segment, as the game draws it:
struct LitVertex {
    float x, y, u, v;
};
constexpr LitVertex kLitTop[12] = {
    {226, 98, 0.816406f, 0.398438f}, {320, 98, 1, 0.398438f},         {320, 229, 1, 0.654297f},
    {226, 98, 0.816406f, 0.398438f}, {320, 229, 1, 0.654297f},        {226, 229, 0.816406f, 0.654297f},
    {320, 98, 1, 0.398438f},         {414, 98, 0.816406f, 0.398438f}, {414, 229, 0.816406f, 0.654297f},
    {320, 98, 1, 0.398438f},         {414, 229, 0.816406f, 0.654297f}, {320, 229, 1, 0.654297f}};
constexpr float kCentreX = 320, kCentreY = 240;
// when the wheel was last drawn (steady clock, ms; its draw is seen in InventoryExtra2d)
std::atomic<int64_t> g_wheel_ms{-1000000};
int64_t NowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

bool IsWheel(const uint8_t* v, uint32_t count, uint32_t stride) {
    if (stride != 24 || (count != 24 && count != 36)) return false;
    float f[6];
    std::memcpy(f, v, sizeof f);
    return f[0] == 171 && f[1] == 91 && f[4] > 0.306f && f[4] < 0.307f && f[5] > 0.271f && f[5] < 0.272f;
}
}  // namespace

// GameInfo::radial_menu_shown: the wheel drawn within the last 100 ms (the mouse points it, and a slot key picks once
// it is up)
bool InventoryShown() { return NowMs() - g_wheel_ms.load() < 100; }

// GameInfo::extra_2d: on the wheel's draw, the lit segment where the mouse points (the top one turned about the centre)
uint32_t InventoryExtra2d(const uint8_t* vertices, uint32_t count, uint32_t stride, uint8_t* out, uint32_t max) {
    if (!IsWheel(vertices, count, stride)) return 0;
    g_wheel_ms = NowMs();
    uint16_t dir = input::RadialDirection();
    if (!dir || max < 12) return 0;
    for (int i = 0; i < 12; i++) {
        float dx = kLitTop[i].x - kCentreX, dy = kLitTop[i].y - kCentreY, x = dx, y = dy;
        if (dir == 2) x = -dx, y = -dy;       // down: half a turn
        else if (dir == 4) x = dy, y = -dx;   // left: a quarter turn back
        else if (dir == 8) x = -dy, y = dx;   // right: a quarter turn on
        uint8_t* o = out + i * stride;
        std::memcpy(o, vertices, stride);  // z and the colour as the wheel's own
        float f[2] = {kCentreX + x, kCentreY + y};
        std::memcpy(o, f, 8);
        float uv[2] = {kLitTop[i].u, kLitTop[i].v};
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
        LOGR("rs3: slot %d: the wheel did not open, given up", g_slot.load() + 1);
        g_slot = -1;
        return;
    }
    if (!pick_until && g_slot_open) pick_until = now + kPickMs;  // opened (and hidden): that way
    if (pick_until && now >= pick_until) {  // picked: both let go
        static int told = 0;
        if (told++ < 8) LOGR("rs3: slot %d picked (%lld ms)", g_slot.load() + 1, (long long)(now - start));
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
