// The profile name wheel with the mouse (2026-12-08), after Ghost Recon 2's (name_entry.cpp there). The name page
// (P_VirtualKeyBoard, known by menus.cpp from the page stack) is a wheel of 26 letters picked with the left stick
// (A at the top, clockwise) and A; the stick let go lights ACCEPT in the middle, A then takes the name. While it is
// up the cursor points the stick from the wheel's middle (hover a letter: it lights), a left click presses A (the
// page has no items, so menus.cpp lets a click press A anywhere), and the cursor in the middle lets the stick go.
// The menus are shown 4:3 (pillarboxed on a wider window): the wheel's middle at half the width and 0.413 of the
// frame's height, the letters about 0.27 of it out, the ring around ACCEPT 0.24 (measured on a 2000 x 1125 shot).
#include <atomic>
#include <cmath>

#include "core/input.h"
#include "core/log.h"

namespace {

constexpr float kMiddleY = 0.413f;  // of the 4:3 frame's height
constexpr float kAccept = 0.2f;     // the middle's reach, of the height: the stick let go there
std::atomic<bool> g_up{false};

}  // namespace

// menus.cpp: the name page is the active page
void SetNameWheel(bool up) {
    if (up != g_up.load()) LOGR("name wheel %s", up ? "up: the mouse points the letters" : "gone");
    g_up = up;
}

// movement.cpp's MovementPad: the cursor points the left stick
void NameEntryPad(int port, input::Pad& pad) {
    if (port != input::KeyboardPort() || !g_up.load() || input::UsingPad()) return;
    int x, y, w, h;
    if (!input::CursorInWindow(x, y, w, h) || h <= 0 || w <= 0) return;
    // the 4:3 frame: the window's height, or its width's 3/4 on a narrower window (letterboxed)
    float fh = std::fmin(float(h), w * 0.75f), fy = (h - fh) * 0.5f;
    float dx = (x - w * 0.5f) / fh, dy = (y - fy - fh * kMiddleY) / fh;  // in heights, y down
    float dist = std::sqrt(dx * dx + dy * dy);
    if (dist < kAccept) {
        pad.lx = pad.ly = 0;  // the middle: ACCEPT
        return;
    }
    pad.lx = int16_t(dx / dist * 32000.0f);
    pad.ly = int16_t(-dy / dist * 32000.0f);  // up is +y
}
