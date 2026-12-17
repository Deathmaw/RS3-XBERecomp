// Keyboard and mouse: held keys and mouse buttons press the controller on port 0 through the bindings in use, and the
// mouse's raw movement is kept for the game side's mouse look. While the mouse looks the cursor is hidden and held in
// the window; the settings overlay, a game menu or another window in front frees it.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"

namespace input {

int64_t NowMs();  // below

namespace {

using Clock = std::chrono::steady_clock;
constexpr auto kWheelHold = std::chrono::milliseconds(80);  // a wheel notch holds its key this long

std::mutex g_lock;
bool g_held[kKeyCount] = {};         // virtual keys and the wheel keys
Clock::time_point g_wheel_until[2];  // up, down
std::atomic<int> g_play_notches{0};  // wheel notches in play not yet taken (TakePlayNotches), up positive
float g_dx = 0, g_dy = 0;            // raw counts not taken yet
// a radial menu open: the mouse's way, held to kRadialReach long, so turning back swings it straight over
float g_radial_x = 0, g_radial_y = 0;
// a D-pad menu held from the keyboard: the direction the mouse points (Pad::buttons bit, 0 none; RadialDirection)
std::atomic<uint16_t> g_radial_dir{0};
// A hold menu's key (radial_menu_analogs: R Reload in Ghost Recon 2) presses its button only once held kMenuHoldMs: a
// tap sends a short press of kMenuTapMs instead. The game counts the hold in frames, and at 90-200 FPS a quick tap
// opened the menu now and then (user, 2026-11-25)
constexpr int64_t kMenuHoldMs = 300, kMenuTapMs = 60;
// the hold time of analog button i (GameInfo::radial_hold_ms, else kMenuHoldMs)
int64_t HoldMs(uint32_t i) { return i < 8 && app::kGame.radial_hold_ms[i] ? app::kGame.radial_hold_ms[i] : kMenuHoldMs; }
int64_t g_key_down_ms[kKeyCount] = {};  // when each hold menu key went down (0 up), MergeKeyboard
constexpr float kRadialReach = 120, kRadialDead = 25;  // raw counts
std::vector<KeyBind> g_binds;
std::atomic<bool> g_game_menu{false};
std::atomic<uint16_t> g_menu_buttons{0};              // held for the game side's cursor ...
std::atomic<uint8_t> g_menu_analogs{0};               // PressMenuAnalog's, held ...
std::atomic<int64_t> g_menu_analogs_until{0};         // ... until then
std::atomic<int64_t> g_menu_buttons_until{0};         // ... until then (steady clock, ms)
std::atomic<bool> g_wheel_sideways{false};            // SetMenuWheelSideways
std::atomic<bool> g_menu_click{true};                 // a left click presses A
std::atomic<bool> g_enter_start{false}, g_escape_start{false};  // SetMenuStart
std::atomic<int> g_menu_escapes{0};  // Escape pressed in a game menu, not yet taken (TakeMenuEscape)
std::atomic<bool> g_text_entry{false};  // SetTextEntry: a game menu's on-screen keyboard is up
std::string g_typed;                    // characters typed for it, not yet taken (TakeTyped; under g_lock)
HWND g_hwnd = nullptr;

// a key that types into a name: its character (letters as capitals), 0 for any other
char TypedChar(uintptr_t vk) {
    if ((vk >= 'A' && vk <= 'Z') || (vk >= '0' && vk <= '9')) return char(vk);
    if (vk >= VK_NUMPAD0 && vk <= VK_NUMPAD9) return char('0' + (vk - VK_NUMPAD0));
    if (vk == VK_OEM_PERIOD || vk == VK_DECIMAL) return '.';
    if (vk == VK_OEM_MINUS || vk == VK_SUBTRACT) return '-';
    return 0;
}
// rebinding: 1 waiting for a key, 2 a key taken
std::atomic<int> g_capture{0};
std::atomic<uint16_t> g_captured{0};

bool HasBinds() {
    std::lock_guard lock(g_lock);
    return !g_binds.empty();
}

bool Active() { return g_hwnd && GetForegroundWindow() == g_hwnd; }

// a radial menu held open (GameInfo::radial_menu_analog or radial_menu_analogs: the button its key presses, held): the
// mouse steers it
// the key of GameInfo::radial_menu_action held
bool RadialActionKeyHeld() {
    if (app::kGame.radial_menu_action < 0 || app::kGame.radial_menu_action_analog < 0) return false;
    for (const KeyBind& b : g_binds)
        if (b.target == PadTarget::Game && b.index == app::kGame.radial_menu_action && b.key && b.key < kWheelUp &&
            g_held[b.key])
            return true;
    return false;
}

// the analog button whose key holds a radial menu open, -1 none
int RadialAnalog() {
    uint32_t mask = app::kGame.radial_menu_analogs;
    if (app::kGame.radial_menu_analog >= 0) mask |= 1u << app::kGame.radial_menu_analog;
    if (!mask || app::MenuOpen() || g_game_menu.load()) return -1;
    if (app::kGame.radial_menu_shown && !app::kGame.radial_menu_shown()) return -1;  // the game's menu not up yet
    for (const KeyBind& b : g_binds)
        if (b.target == PadTarget::Analog && b.index < 8 && (mask >> b.index & 1) && b.key && b.key < kWheelUp &&
            g_held[b.key] &&
            (!(app::kGame.radial_tap_analogs >> b.index & 1) || (g_key_down_ms[b.key] && NowMs() - g_key_down_ms[b.key] >= HoldMs(b.index))))
            return b.index;
    if (RadialActionKeyHeld()) return app::kGame.radial_menu_action_analog;
    return -1;
}
bool RadialOpen() { return RadialAnalog() >= 0; }

}  // namespace

// a D-pad menu held open from the keyboard: the game side holds back the pick a released direction makes
bool RadialMenuHeld() { return app::kGame.radial_menu_dpad && Active() && RadialOpen(); }
bool RadialActionHeld() { return Active() && !app::MenuOpen() && !g_game_menu.load() && RadialActionKeyHeld(); }
uint16_t RadialDirection() { return RadialMenuHeld() ? g_radial_dir.load() : 0; }

namespace {

bool Looks() { return Active() && !app::MenuOpen() && !g_game_menu.load() && HasBinds() && !RadialOpen(); }

// the cursor hidden and held in the client area while the mouse looks, free otherwise
void Capture(bool on) {
    static bool captured = false;
    if (on) {
        RECT r;
        GetClientRect(g_hwnd, &r);
        POINT a{r.left, r.top}, b{r.right, r.bottom};
        ClientToScreen(g_hwnd, &a);
        ClientToScreen(g_hwnd, &b);
        RECT clip{a.x, a.y, b.x, b.y};
        ClipCursor(&clip);
    } else if (captured) {
        ClipCursor(nullptr);
    }
    captured = on;
}

void Set(uint16_t key, bool down) {
    std::lock_guard lock(g_lock);
    if (key < kKeyCount) g_held[key] = down;
}

// rebinding: a press is kept rather than pressed
bool Captures(uint16_t key) {
    if (g_capture.load() != 1) return false;
    if (key == VK_ESCAPE) {
        g_capture = 0;
        return true;
    }
    g_captured = key;
    g_capture = 2;
    return true;
}

// left and right Shift, Ctrl and Alt are told apart by the scan code
uint16_t KeyOf(uintptr_t wp, intptr_t lp) {
    uint16_t vk = uint16_t(wp & 0xFF);
    UINT scan = (lp >> 16) & 0xFF;
    bool ext = (lp >> 24) & 1;
    if (vk == VK_SHIFT) return uint16_t(MapVirtualKeyW(scan, MAPVK_VSC_TO_VK_EX));
    if (vk == VK_CONTROL) return ext ? VK_RCONTROL : VK_LCONTROL;
    if (vk == VK_MENU) return ext ? VK_RMENU : VK_LMENU;
    return vk;
}

}  // namespace

void SetKeys(const std::vector<KeyBind>& binds) {
    std::lock_guard lock(g_lock);
    g_binds = binds;
}

std::string KeyName(uint16_t key) {
    switch (key) {
        case 0: return "";
        case VK_LBUTTON: return "LEFT MOUSE";
        case VK_RBUTTON: return "RIGHT MOUSE";
        case VK_MBUTTON: return "MIDDLE MOUSE";
        case VK_XBUTTON1: return "MOUSE 4";
        case VK_XBUTTON2: return "MOUSE 5";
        case kWheelUp: return "WHEEL UP";
        case kWheelDown: return "WHEEL DOWN";
        case kWheel: return "WHEEL";
        case VK_LSHIFT: return "LEFT SHIFT";
        case VK_RSHIFT: return "RIGHT SHIFT";
        case VK_LCONTROL: return "LEFT CTRL";
        case VK_RCONTROL: return "RIGHT CTRL";
        case VK_LMENU: return "LEFT ALT";
        case VK_RMENU: return "RIGHT ALT";
    }
    UINT scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC);
    switch (key) {  // these share scan codes with the number pad: the extended bit picks them
        case VK_LEFT: case VK_RIGHT: case VK_UP: case VK_DOWN: case VK_PRIOR: case VK_NEXT: case VK_END:
        case VK_HOME: case VK_INSERT: case VK_DELETE: case VK_DIVIDE: case VK_NUMLOCK:
            scan |= 0x100;
    }
    wchar_t text[64];
    int n = GetKeyNameTextW(LONG(scan << 16), text, 64);
    std::string out;
    for (int i = 0; i < n; i++) out += text[i] < 128 ? char(std::toupper(int(text[i]))) : '?';
    if (out.empty()) {
        char hex[16];
        std::snprintf(hex, sizeof(hex), "KEY %02X", key);
        out = hex;
    }
    return out;
}

void StartKeyCapture() {
    g_captured = 0;
    g_capture = 1;
}
void CancelKeyCapture() { g_capture = 0; }
bool CapturingKey() { return g_capture.load() == 1; }
bool TakeCapturedKey(uint16_t& key) {
    int two = 2;
    if (!g_capture.compare_exchange_strong(two, 0)) return false;
    key = g_captured.load();
    return true;
}

void AttachWindow(void* hwnd) {
    g_hwnd = static_cast<HWND>(hwnd);
    RAWINPUTDEVICE rid{0x01, 0x02, 0, g_hwnd};  // generic desktop, mouse
    if (!RegisterRawInputDevices(&rid, 1, sizeof(rid))) LOGW("input: raw mouse input not registered");
}

bool OnWindowMessage(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp) {
    (void)hwnd;
    switch (msg) {
        case WM_KEYDOWN:
        case WM_SYSKEYDOWN: {
            uint16_t key = KeyOf(wp, lp);
            if (wp != VK_F10 && wp != VK_F9) NoteInput(false);  // the keyboard used: its icons
            if (wp == VK_ESCAPE && !(lp & (1 << 30)) && g_game_menu.load() && !app::MenuOpen()) g_menu_escapes++;
            if (!(lp & (1 << 30)) && wp != VK_F10 && Captures(key)) return true;
            if (app::MenuOpen() || !HasBinds()) return false;
            if (!(lp & (1 << 30)) && g_text_entry.load() && g_game_menu.load()) {
                if (char c = TypedChar(wp)) {
                    std::lock_guard lock(g_lock);
                    if (g_typed.size() < 32) g_typed += c;
                }
            }
            Set(key, true);
            return wp != VK_F10 && wp != VK_F4 && wp != VK_F3;  // the overlay's key, Alt+F4 and F3 go on
        }
        case WM_KEYUP:
        case WM_SYSKEYUP:
            if (wp == VK_SHIFT) {  // both: a key up for one Shift is not always sent while the other is held
                Set(VK_LSHIFT, false);
                Set(VK_RSHIFT, false);
            }
            Set(KeyOf(wp, lp), false);
            // Alt alone would open the window's system menu on its release, and the game would stop taking keys
            return wp == VK_MENU && !app::MenuOpen() && HasBinds();
        case WM_LBUTTONDOWN:
        case WM_RBUTTONDOWN:
        case WM_MBUTTONDOWN:
        case WM_XBUTTONDOWN: {
            uint16_t key = msg == WM_LBUTTONDOWN   ? VK_LBUTTON
                           : msg == WM_RBUTTONDOWN ? VK_RBUTTON
                           : msg == WM_MBUTTONDOWN ? VK_MBUTTON
                           : GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2;
            NoteInput(false);
            if (Captures(key)) return true;
            Set(key, !app::MenuOpen());
            return false;
        }
        case WM_LBUTTONUP: Set(VK_LBUTTON, false); return false;
        case WM_RBUTTONUP: Set(VK_RBUTTON, false); return false;
        case WM_MBUTTONUP: Set(VK_MBUTTON, false); return false;
        case WM_XBUTTONUP: Set(GET_XBUTTON_WPARAM(wp) == XBUTTON1 ? VK_XBUTTON1 : VK_XBUTTON2, false); return false;
        case WM_MOUSEWHEEL: {
            int notches = GET_WHEEL_DELTA_WPARAM(wp) / WHEEL_DELTA;
            if (notches && Captures(notches > 0 ? kWheelUp : kWheelDown)) return true;
            if (app::MenuOpen()) return false;
            // in play (Looks and RadialOpen take g_lock themselves: asked before it is held)
            if (notches && (Looks() || RadialOpen())) g_play_notches += notches;
            if (notches) {
                std::lock_guard lock(g_lock);
                g_wheel_until[notches > 0 ? 0 : 1] = Clock::now() + kWheelHold;
            }
            return false;
        }
        case WM_INPUT: {
            RAWINPUT ri;
            UINT size = sizeof(ri);
            if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lp), RID_INPUT, &ri, &size, sizeof(RAWINPUTHEADER)) == UINT(-1))
                return false;
            if (ri.header.dwType == RIM_TYPEMOUSE && !(ri.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE)) {
                float mx = float(ri.data.mouse.lLastX), my = float(ri.data.mouse.lLastY);
                if (std::abs(mx) + std::abs(my) > 3) NoteInput(false);  // the mouse moved, not a twitch
                if (Looks()) {
                    std::lock_guard lock(g_lock);
                    g_dx += mx;
                    g_dy += my;
                } else if (Active() && RadialOpen()) {
                    std::lock_guard lock(g_lock);
                    g_radial_x += mx;
                    g_radial_y += my;
                    float length = std::sqrt(g_radial_x * g_radial_x + g_radial_y * g_radial_y);
                    if (length > kRadialReach) {
                        g_radial_x *= kRadialReach / length;
                        g_radial_y *= kRadialReach / length;
                    }
                }
            }
            return false;
        }
        case WM_SETCURSOR:
            Capture(Looks() || (Active() && RadialOpen()));
            if ((Looks() || (Active() && RadialOpen())) && LOWORD(lp) == HTCLIENT) {
                SetCursor(nullptr);
                return true;
            }
            return false;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) ReleaseAll();
            return false;
        default:
            return false;
    }
}

void ReleaseAll() {
    {
        std::lock_guard lock(g_lock);
        std::fill(std::begin(g_held), std::end(g_held), false);
        g_wheel_until[0] = g_wheel_until[1] = {};
        g_dx = g_dy = 0;
    }
    Capture(false);
}

bool TakeMouse(float& dx, float& dy) {
    bool looks = Looks();
    Capture(looks || (Active() && RadialOpen()));  // a radial menu open: still hidden and held
    std::lock_guard lock(g_lock);
    dx = g_dx;
    dy = g_dy;
    g_dx = g_dy = 0;
    return looks && (dx != 0 || dy != 0);
}

void SetGameMenu(bool menu) { g_game_menu = menu; }

int64_t NowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

void SetMenuWheelSideways(bool sideways) { g_wheel_sideways = sideways; }

void PressMenuAnalog(uint8_t analogs, uint32_t ms) {
    g_menu_analogs = analogs;
    g_menu_analogs_until = NowMs() + ms;
}

void PressMenuButtons(uint16_t buttons, uint32_t ms) {
    g_menu_buttons = buttons;
    g_menu_buttons_until = NowMs() + ms;
}

void SetMenuClick(bool presses) { g_menu_click = presses; }

void SetTextEntry(bool on) {
    if (g_text_entry.exchange(on) == on || on) return;
    std::lock_guard lock(g_lock);
    g_typed.clear();
}

bool TakeTyped(char& c) {
    std::lock_guard lock(g_lock);
    if (g_typed.empty()) return false;
    c = g_typed.front();
    g_typed.erase(0, 1);
    return true;
}

void SetMenuStart(bool enter, bool escape) {
    g_enter_start = enter;
    g_escape_start = escape;
}

bool CursorInWindow(int& x, int& y, int& width, int& height) {
    POINT p;
    RECT r;
    if (!g_hwnd || !GetCursorPos(&p) || !ScreenToClient(g_hwnd, &p) || !GetClientRect(g_hwnd, &r)) return false;
    x = p.x;
    y = p.y;
    width = r.right;
    height = r.bottom;
    return x >= 0 && y >= 0 && x < width && y < height;
}

bool MouseLooks() { return Looks(); }

namespace {
std::atomic<bool> g_using_pad{false};
}
bool UsingPad() { return g_using_pad.load(); }
bool ActionHeld(uint8_t index) {
    // a D-pad hold menu takes only the mouse: the game's own movement keys still move, at any speed, as the
    // controller's stick does with the menu up (Rainbow Six 3's inventory wheel; user, 2026-12-11)
    bool dpad_menu = app::kGame.radial_menu_dpad && Active() && !app::MenuOpen() && !g_game_menu.load() && HasBinds();
    if (!Looks() && !dpad_menu) return false;
    std::lock_guard lock(g_lock);
    for (const KeyBind& b : g_binds)
        if (b.target == PadTarget::Game && b.index == index && b.key && b.key < kWheelUp && g_held[b.key]) return true;
    return false;
}
int TakePlayNotches() { return g_play_notches.exchange(0); }
bool TakeMenuEscape() { return g_menu_escapes.exchange(0) > 0; }
void NoteInput(bool pad) {
    // to the keyboard: its player's controller's motors stopped (the other players' rumble on)
    if (g_using_pad.exchange(pad) && !pad) StopPortRumble(KeyboardPort());
}

// the keyboard's and the mouse's presses over its port's controller (input.cpp's Poll; the port the overlay's Input
// Devices gives it, port 0 by default)
void MergeKeyboard(int port, Pad& p) {
    if (port < 0 || port != KeyboardPort()) return;
    std::lock_guard lock(g_lock);
    if (g_binds.empty()) return;
    p.connected = true;  // the keyboard is a controller on its port
    if (!Active() || app::MenuOpen()) return;
    Clock::time_point now = Clock::now();
    bool wheel[2] = {now < g_wheel_until[0], now < g_wheel_until[1]};
    int lx = 0, ly = 0, rx = 0, ry = 0;
    int slow = 0;  // percent of full the keys move the left stick, 0 full
    // a game menu: the mouse works it as a PC menu, left click selects (A), right click goes back (B), the wheel
    // steps up and down (the D-pad); its game bindings (fire, aim, weapon) are left out
    bool menu = g_game_menu.load();
    // The layouts switch (a menu opened or closed): keys held then count only once let go, so Escape that opened the
    // pause menu (Start in play) does not close it again at once (Back in menus)
    static bool was_menu = false;
    static bool stale[kKeyCount] = {};
    // ... but a key held from play into a menu keeps pressing its play button until let go, as a controller's button
    // stays held: Ghost Recon 2's scoreboard (Back, Tab) pauses the game, and Back let go at once closed it again
    // (user, 2026-11-21)
    static bool carried[kKeyCount] = {};
    if (menu != was_menu) {
        std::copy(std::begin(g_held), std::end(g_held), std::begin(stale));
        if (menu) std::copy(std::begin(g_held), std::end(g_held), std::begin(carried));
        else std::fill(std::begin(carried), std::end(carried), false);
        was_menu = menu;
    }
    for (size_t k = 0; k < kKeyCount; k++)
        if (!g_held[k]) stale[k] = carried[k] = false;
    auto carry_buttons = [&] {
        for (const KeyBind& b : g_binds)
            if (b.target == PadTarget::Button && b.key && b.key < kKeyCount && carried[b.key])
                p.buttons |= uint16_t(1u << b.index);
    };
    auto held = [&](uint16_t k) { return g_held[k] && !stale[k]; };
    // Game menus have their own keys, the same for everyone, so the icons can name them (GameInfo::key_actions are
    // play's): A Enter, Space or a click on an item; B Escape, Backspace or right click; X and Y their letters; the
    // D-pad the arrows and the wheel; the shoulders (pages, tabs) Q and E
    // An on-screen keyboard (SetTextEntry): letters and digits type (TakeTyped, the game side picks their keys), so
    // they press nothing here; Backspace, Space, Shift and Delete press the keyboard's Back (left shoulder), Space
    // (right shoulder), Shift (X) and Clear (Y), Enter its Done (Start); Escape, a click and the arrows as in any menu
    if (menu && g_text_entry.load()) {
        if (held(VK_LBUTTON) && g_menu_click.load()) p.analog[0] = 0xFF;
        if (held(VK_RBUTTON) || held(VK_ESCAPE)) p.analog[1] = 0xFF;
        if (held(VK_LSHIFT) || held(VK_RSHIFT)) p.analog[2] = 0xFF;
        if (held(VK_DELETE)) p.analog[3] = 0xFF;
        if (held(VK_BACK)) p.analog[6] = 0xFF;
        if (held(VK_SPACE)) p.analog[7] = 0xFF;
        if (held(VK_RETURN)) p.buttons |= 1u << 4;
        if (held(VK_UP) || wheel[0]) p.buttons |= 1u << 0;
        if (held(VK_DOWN) || wheel[1]) p.buttons |= 1u << 1;
        if (held(VK_LEFT)) p.buttons |= 1u << 2;
        if (held(VK_RIGHT)) p.buttons |= 1u << 3;
        if (NowMs() < g_menu_buttons_until.load()) p.buttons |= g_menu_buttons.load();
        if (NowMs() < g_menu_analogs_until.load())
            for (int i = 0; i < 8; i++)
                if (g_menu_analogs.load() & (1u << i)) p.analog[i] = 0xFF;
        return;
    }
    if (menu) {
        bool accept = (held(VK_LBUTTON) && g_menu_click.load()) || held(VK_RETURN) || held(VK_SPACE);

        if (accept) p.analog[0] = 0xFF;
        if (accept && g_enter_start.load()) p.buttons |= 1u << 4;  // Start, on a page that takes only it
        if (held(VK_RBUTTON) || held(VK_ESCAPE) || held(VK_BACK)) p.analog[1] = 0xFF;
        if (held('X')) p.analog[2] = 0xFF;
        if (held('Y')) p.analog[3] = 0xFF;
        if (held('Q')) p.analog[6] = 0xFF;
        if (held('E')) p.analog[7] = 0xFF;
        if (held('M')) p.buttons |= 1u << 4;  // Start: a menu's own "Menu" prompt (Ghost Recon 2's map and campaign lists)
        carry_buttons();
        // Back and Start keep their play keys where the menus do not use them: Ghost Recon 2's scoreboard (Back, Tab)
        // pauses into a menu and closes with Back again
        for (const KeyBind& b : g_binds) {
            if (b.target != PadTarget::Button || (b.index != 4 && b.index != 5) || !b.key || b.key >= kKeyCount) continue;
            static constexpr uint16_t kMenuKeys[] = {VK_LBUTTON, VK_RBUTTON, VK_RETURN, VK_SPACE, VK_ESCAPE, VK_BACK,
                                                     'X', 'Y', 'Q', 'E', 'M', 'W', 'A', 'S', 'D', VK_UP, VK_DOWN, VK_LEFT, VK_RIGHT};
            if (std::find(std::begin(kMenuKeys), std::end(kMenuKeys), b.key) != std::end(kMenuKeys)) continue;
            if (held(b.key)) p.buttons |= uint16_t(1u << b.index);
        }
        // the wheel: up and down, or with SetMenuWheelSideways left (up) and right (down)
        bool side = g_wheel_sideways.load();
        if (held(VK_UP) || held('W') || (wheel[0] && !side)) p.buttons |= 1u << 0;
        if (held(VK_DOWN) || held('S') || (wheel[1] && !side)) p.buttons |= 1u << 1;
        // W A S D step as the arrows too (GR2's split screen settings list first: its choices with the left hand; user,
        // 2026-12-04)
        if (held(VK_LEFT) || held('A') || (wheel[0] && side)) p.buttons |= 1u << 2;
        if (held(VK_RIGHT) || held('D') || (wheel[1] && side)) p.buttons |= 1u << 3;
        if (NowMs() < g_menu_buttons_until.load()) p.buttons |= g_menu_buttons.load();
        if (NowMs() < g_menu_analogs_until.load())
            for (int i = 0; i < 8; i++)
                if (g_menu_analogs.load() & (1u << i)) p.analog[i] = 0xFF;
        return;
    }
    // a radial menu open: the left stick points the mouse's way (the movement keys left out); closed, forgotten
    bool radial = !menu && RadialOpen();
    if (!radial) g_radial_x = g_radial_y = 0;
    // the hold menus' buttons (radial_menu_analogs): taps waiting to be sent as short presses
    uint32_t hold_mask = app::kGame.radial_tap_analogs;
    static int64_t tap_until[8] = {};
    for (const KeyBind& b : g_binds) {
        if (radial && !app::kGame.radial_menu_dpad && b.target == PadTarget::LeftStick) continue;
        bool mouse = b.key == VK_LBUTTON || b.key == VK_RBUTTON || b.key == VK_MBUTTON || b.key == VK_XBUTTON1 ||
                     b.key == VK_XBUTTON2 || b.key >= kWheelUp;
        if (menu && mouse) continue;
        bool down = b.key == kWheelUp     ? wheel[0]
                    : b.key == kWheelDown ? wheel[1]
                    : b.key == kWheel     ? wheel[0] || wheel[1]
                                          : b.key && b.key < kKeyCount && held(b.key);
        // a hold menu's key: its button only once held kMenuHoldMs; let go sooner, a short press (a tap) instead
        if (b.target == PadTarget::Analog && b.index < 8 && (hold_mask >> b.index & 1) && b.key && b.key < kWheelUp) {
            int64_t now_ms = NowMs();
            if (down && !g_key_down_ms[b.key]) g_key_down_ms[b.key] = now_ms;
            if (!down && g_key_down_ms[b.key]) {
                if (now_ms - g_key_down_ms[b.key] < HoldMs(b.index)) tap_until[b.index] = now_ms + kMenuTapMs;
                g_key_down_ms[b.key] = 0;
            }
            down = down && now_ms - g_key_down_ms[b.key] >= HoldMs(b.index);
        }
        if (!down) continue;
        switch (b.target) {
            case PadTarget::Button: p.buttons |= uint16_t(1u << b.index); break;
            case PadTarget::Analog: if (b.index < 8) p.analog[b.index] = 0xFF; break;
            case PadTarget::SlowWalk: slow = std::clamp(int(b.index), 1, 100); break;
            case PadTarget::Game:  // ActionHeld; the menu action presses its analog button too
                if (b.index == app::kGame.radial_menu_action && app::kGame.radial_menu_action_analog >= 0 &&
                    app::kGame.radial_menu_action_analog < 8)
                    p.analog[app::kGame.radial_menu_action_analog] = 0xFF;
                break;
            case PadTarget::LeftStick:
            case PadTarget::RightStick: {
                int& x = b.target == PadTarget::LeftStick ? lx : rx;
                int& y = b.target == PadTarget::LeftStick ? ly : ry;
                if (b.index == 0) y += 1;
                if (b.index == 1) y -= 1;
                if (b.index == 2) x -= 1;
                if (b.index == 3) x += 1;
                break;
            }
        }
    }
    // presses the game side makes (PressMenuButtons / PressMenuAnalog) work in play too: Ghost Recon 2 skips a cutscene
    // with a click (A)
    if (NowMs() < g_menu_buttons_until.load()) p.buttons |= g_menu_buttons.load();
    if (NowMs() < g_menu_analogs_until.load())
        for (int i = 0; i < 8; i++)
            if (g_menu_analogs.load() & (1u << i)) p.analog[i] = 0xFF;
    for (int i = 0; i < 8; i++)  // a hold menu key's tap: its button pressed briefly
        if (NowMs() < tap_until[i]) p.analog[i] = 0xFF;
    // Slow Walk on Toggle (Settings::slow_walk_mode): a press switches it on and off; its percent kept from the bind
    {
        static bool was = false, on = false;
        static int percent = 50;
        if (slow) percent = slow;
        if (app::Get().slow_walk_mode == 1) {
            if (slow && !was) on = !on;
            was = slow != 0;
            slow = on ? percent : 0;
        } else {
            was = on = false;
        }
    }
    auto full = [](int v, int16_t pad) { return v > 0 ? int16_t(32767) : v < 0 ? int16_t(-32768) : pad; };
    // slow: the stick that far over in any direction, a diagonal no further than straight (games read the stick's
    // length, and a dead zone takes a short one)
    float reach = 32767.0f * float(slow) / 100.0f * (lx && ly ? 0.70710678f : 1.0f);
    auto part = [reach](int v, int16_t pad) { return v ? int16_t(v > 0 ? reach : -reach) : pad; };
    p.lx = slow ? part(lx, p.lx) : full(lx, p.lx);
    p.ly = slow ? part(ly, p.ly) : full(ly, p.ly);
    p.rx = full(rx, p.rx);
    p.ry = full(ry, p.ry);
    float length = std::sqrt(g_radial_x * g_radial_x + g_radial_y * g_radial_y);
    // D-pad menus (GR2): a direction pressed highlights, let go it picks. From the keyboard the mouse's way presses
    // one direction at a time and the game side does not pick while the menu's key is held (RadialMenuHeld); the key
    // let go, its button is held kCommitMs longer while the last direction is pressed again and let go: picked then.
    constexpr int64_t kCommitMs = 60;
    static uint16_t dpad_now = 0;
    static int held_analog = -1, commit_analog = -1;
    static uint16_t commit_dir = 0;
    static int64_t commit_at = 0;
    bool dpad_menu = radial && app::kGame.radial_menu_dpad;
    if (dpad_menu) {
        held_analog = RadialAnalog();
        if (length > kRadialDead) {
            // the nearest of the four D-pad directions (up, down, left, right: Pad::buttons bits 0-3)
            bool across = std::fabs(g_radial_x) > std::fabs(g_radial_y);
            dpad_now = uint16_t(1u << (across ? (g_radial_x < 0 ? 2 : 3) : (g_radial_y < 0 ? 0 : 1)));
        }
        if (!app::kGame.radial_pick_on_release) p.buttons |= dpad_now;  // else sent as the key is let go
        g_radial_dir = dpad_now;
    } else if (held_analog >= 0) {  // the menu's key just let go
        if (dpad_now && app::kGame.radial_menu_dpad) {
            commit_analog = held_analog;
            commit_dir = dpad_now;
            commit_at = NowMs();
        }
        held_analog = -1;
        dpad_now = 0;
        g_radial_dir = 0;
    }
    if (commit_analog >= 0) {
        int64_t t = NowMs() - commit_at;
        if (t < 2 * kCommitMs) {
            p.analog[commit_analog] = 0xFF;
            if (t < kCommitMs) p.buttons |= commit_dir;  // pressed again, then let go: the pick
        } else {
            commit_analog = -1;
        }
    }
    if (!dpad_menu && radial && length > kRadialDead) {
        p.lx = int16_t(std::clamp(g_radial_x / length * 32767.0f, -32767.0f, 32767.0f));
        p.ly = int16_t(std::clamp(-g_radial_y / length * 32767.0f, -32767.0f, 32767.0f));  // mouse up, stick up
    }
}

}  // namespace input
