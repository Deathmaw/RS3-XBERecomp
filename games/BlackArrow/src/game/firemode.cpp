// Fire selector (2026-12-11, the user's idea; keyboard and mouse only). Key action "Fire Mode" (game_info.cpp, B)
// switches Single and Auto in play. Single: a press of Fire (the mouse's right trigger, merged into the keyboard's
// pad) goes through for the frame it began in, then the trigger is held released until Fire is let go, so one round is fired however
// long the button is held. Auto: the game's own. A controller's trigger is never touched (the keyboard and mouse
// must be the device in use). On a switch, "SINGLE" or "AUTO" shows under the crosshair for a moment.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"
#include "imgui.h"
#include "xdk/d3d8.h"

namespace {
using Clock = std::chrono::steady_clock;
constexpr uint8_t kFireMode = 10;                      // game_info.cpp key action index
constexpr float kShow = 1.5f;                          // seconds the text stays after a switch
constexpr uint8_t kPressed = 30;                       // the trigger's value taken as pressed

std::atomic<bool> g_single{false};
std::atomic<int64_t> g_switched{0};  // Clock ticks at the last switch, 0 none yet

// the trigger of a Single press: pass, then held released
bool g_down = false;
uint32_t g_down_frame = 0;  // the frame (Presents) the press began in

float SinceSwitch() {
    int64_t at = g_switched.load();
    if (!at) return 1e9f;
    return std::chrono::duration<float>(Clock::now().time_since_epoch() - Clock::duration(at)).count();
}
}  // namespace

// mouse.cpp, each frame: the switch key on its press (ActionHeld is false outside play)
void FireModeFrame() {
    static bool was = false;
    bool now = input::ActionHeld(kFireMode);
    if (now && !was) {
        g_single = !g_single.load();
        g_switched = Clock::now().time_since_epoch().count();
        LOGR("rs3ba: fire mode %s", g_single.load() ? "single" : "auto");
    }
    was = now;
}

// movement.cpp MovementPad: the keyboard's port's pad before the game reads it
void FireModePad(input::Pad& p) {
    uint8_t& trigger = p.analog[7];
    if (!g_single.load() || input::UsingPad()) {
        g_down = false;
        return;
    }
    if (trigger < kPressed) {
        g_down = false;
        return;
    }
    // the press goes through for the one frame it began in, the game's trigger read of that frame: 50 ms let a fast
    // weapon fire two rounds (user, 2026-12-11)
    uint32_t frame = d3d::Presents();
    if (!g_down) {
        g_down = true;
        g_down_frame = frame;
    }
    if (frame != g_down_frame) trigger = 0;
}

bool KeyboardView(float r[4]);  // freelook.cpp: the keyboard player's view in split screen

// GameInfo::ui: the mode's name under the crosshair after a switch: two blinks, then a fade
void FireModeUi(double) {
    float t = SinceSwitch();
    if (t >= kShow) return;
    if (t < 0.4f && int(t / 0.1f) % 2 == 1) return;  // blinks off at 0.1-0.2 and 0.3-0.4 s
    float alpha = t < 1.0f ? 1.0f : 1.0f - (t - 1.0f) / (kShow - 1.0f);
    // the game's picture in the window as the runtime shows it (BlitFrame): wide in play, letter or pillar boxed
    ImVec2 win = ImGui::GetIO().DisplaySize;
    float aspect = app::Widescreen() ? app::WideAspect() : 4.0f / 3.0f;
    float vw = std::min(win.x, win.y * aspect), vh = vw / aspect;
    float cx = win.x * 0.5f, cy = win.y * 0.5f;
    // split screen: under the keyboard player's crosshair, the middle of their view (user, 2026-12-14: it showed in the
    // middle of the screen); the view in guest pixels of the 640 x 480 picture
    float view[4];
    if (KeyboardView(view)) {
        cx += ((view[0] + view[2] * 0.5f) / 640.0f - 0.5f) * vw;
        cy += ((view[1] + view[3] * 0.5f) / 480.0f - 0.5f) * vh;
        vh *= view[3] / 480.0f;
    }
    // under the crosshair's circle (0.108 of the clip height tall, its bottom at -0.054): text from -0.075 down
    const char* text = g_single.load() ? "SINGLE" : "AUTO";
    float size = std::max(12.0f, vh * 0.032f);
    ImFont* font = ImGui::GetFont();
    ImVec2 extent = font->CalcTextSizeA(size, 1e9f, 0, text);
    ImVec2 at(cx - extent.x * 0.5f, cy + vh * 0.5f * 0.075f);
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    auto a = [&](float k) { return int(255 * alpha * k); };
    dl->AddText(font, size, ImVec2(at.x + 1, at.y + 1), IM_COL32(0, 0, 0, a(0.8f)), text);
    dl->AddText(font, size, at, IM_COL32(215, 215, 205, a(1.0f)), text);
}
