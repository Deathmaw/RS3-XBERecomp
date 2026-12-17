// Button icons as the keyboard and mouse's keys while they are in use (2026-12-08, after Ghost Recon 2's and AARoaS's).
// Nothing of the game's is shipped: the first time each texture below is seen it is saved from the player's own copy
// into textures\replacement\@kbsrc\ (a group never switched on, texturedumper::AddMaker), and from that two versions
// are drawn at 4x, an exact copy with key caps over the buttons:
//   @kbmenu: the menus' own keys (core/keyboard.cpp's menu layout): A Enter, B Esc, X X, Y Y, L Q, R E, Start M
//   @kbplay: play's bindings (game_info.cpp key actions), drawn again whenever a binding changes
// The groups follow the device used last (input::UsingPad) and whether a game menu has the input (mouse.cpp).
// Textures and their cells found in a texture dump (2026-12-08, texturedumper keys):
//   the menus' prompt bar: A, B, X and Y each a 32x32 texture of their own (Black Arrow's own, texture dump of the
//   main menu 2026-12-12: A 82a7822405a022eb, B 5bc16ce2882e19c4, X 9f0d5ad8b2c5d67b, Y b30111b000daff0b)
//   the menus' atlas (512x256, the controller picture of the controls screen): L and R squares top left and right
//   (the name wheel's "Switch to numbers"); its small A B X Y and lettered caps are left as the game's
//   play's HUD atlas (512x512): Y and X, A and B (small and big), Start and Back, White and Black, and the sticks
//   (2026-12-09: the left one as the movement keys, the right one as a mouse with arrows). Its lettered caps (R L D I
//   G S) are key caps already, the game's own labels: left as they are
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objidl.h>
#include <gdiplus.h>
#pragma comment(lib, "gdiplus.lib")

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/texturedumper.h"

namespace {

namespace gp = Gdiplus;
namespace fs = std::filesystem;

constexpr int kScale = 4;  // drawn at 4x for sharp keys

// a button's box in a texture, with play's action and the menus' key (0: left as the game's)
struct Cell {
    int x, y, w, h;
    const char* action;  // play's binding (GameInfo::key_actions name), null: left as the game's
    uint16_t menu_key;
    float size = 1.0f;   // the key's share of the cell (the prompt bar's icons: their text starts right after them)
    const char* action2 = nullptr;  // a second key beside the first (the left stick's left and right: A, D)
    uint16_t menu_key2 = 0;
};

// not keys: the mouse moved, drawn as a mouse with arrows (the right stick, the view), in play and menus alike
constexpr uint16_t kMouseVertical = 0xF101, kMouseHorizontal = 0xF102;
constexpr uint16_t kKeyboardPicture = 0xF103;  // a cell drawn as the keyboard and mouse picture (action "@keyboard")
struct Sheet {
    uint64_t key;
    const char* stem;  // its size and key, as texturedumper names it
    int w, h;
    std::vector<Cell> cells;
};
const Sheet kSheets[] = {
    {0x82a7822405a022ebull, "32x32_82a7822405a022eb", 32, 32, {{0, 0, 32, 32, "Action / Select", VK_RETURN, 0.75f}}},  // A
    {0x5bc16ce2882e19c4ull, "32x32_5bc16ce2882e19c4", 32, 32, {{0, 0, 32, 32, "Heat Vision", VK_ESCAPE, 0.75f}}},     // B
    {0x9f0d5ad8b2c5d67bull, "32x32_9f0d5ad8b2c5d67b", 32, 32, {{0, 0, 32, 32, "Reload", 'X', 0.75f}}},                 // X
    {0xb30111b000daff0bull, "32x32_b30111b000daff0b", 32, 32, {{0, 0, 32, 32, "Night Vision", 'Y', 0.75f}}},           // Y
    {0xcd7a73b5343e3184ull, "512x256_cd7a73b5343e3184", 512, 256,
     {// the controller picture (the tutorial's, the controls screen's): in play a keyboard and mouse instead, the tutorial's
      // highlights moved onto it (KeyboardQuads); in menus the controller as it is, its triggers' L and R as Q and E
      {0, 0, 271, 205, "@keyboard", 0},
      {4, 2, 22, 25, nullptr, 'Q'},             // L (left trigger)
      {246, 2, 22, 25, nullptr, 'E'},           // R (right trigger)
      // the small buttons bottom left (the tutorial box's prompts)
      {0, 239, 17, 17, "Action / Select", VK_RETURN},
      {17, 239, 18, 17, "Heat Vision", VK_ESCAPE},
      {35, 239, 17, 17, "Reload", 'X'},
      {52, 239, 18, 17, "Night Vision", 'Y'},
      // the faded buttons bottom right: the tutorial box's skip prompt (A)
      {385, 234, 21, 20, "Reload", 'X'},
      {407, 234, 20, 20, "Night Vision", 'Y'},
      {428, 234, 20, 20, "Heat Vision", VK_ESCAPE},
      {449, 234, 20, 20, "Action / Select", VK_RETURN}}},
    // the name wheel's L and R ("Switch to numbers"), each a 32x32 texture, the cap 0.6 of it (Black Arrow's:
    // texture dump 2026-12-12)
    {0xe811d2b594f9b36dull, "32x32_e811d2b594f9b36d", 32, 32, {{0, 0, 32, 32, "Switch Weapon", 'Q', 0.6f}}},  // L
    {0x43bf1a0c451fe1f1ull, "32x32_43bf1a0c451fe1f1", 32, 32, {{0, 0, 32, 32, "Fire", 'E', 0.6f}}},           // R
    {0x2e7cefbe3310b822ull, "512x512_2e7cefbe3310b822", 512, 512,
     {{0, 0, 33, 34, "Night Vision", 'Y'},     // Y
      {33, 0, 34, 34, "Reload", 'X'},          // X
      {0, 42, 17, 19, "Action / Select", VK_RETURN},  // A, small
      {17, 42, 18, 19, "Heat Vision", VK_ESCAPE},     // B, small
      {0, 61, 33, 35, "Action / Select", VK_RETURN},  // A
      {33, 61, 34, 35, "Heat Vision", VK_ESCAPE},     // B
      {178, 47, 17, 17, "Pause Menu", 'M'},    // Start, under its label
      {177, 77, 17, 17, "Map", 0},             // Back, under its label
      {258, 0, 34, 34, "Go Code Zulu", 0},     // White
      {294, 0, 34, 34, "Team Hold", 0},        // Black
      // its big lettered caps R (the right trigger: the command menu's Toggle Zulu Go Code, user 2026-12-11) as Fire's
      // key; which of the two the HUD draws is not measured. The small ones are the D-pad's (D with R: right), kept
      // (each box 1 texel wider left and up, 2 right and down: the game's quad takes in the cap's dark surround and
      // its edge showed as lines round the mouse; user screenshot)
      {312, 170, 25, 28, "Fire", 0},
      {384, 195, 25, 29, "Fire", 0},
      // and the L beside the first R (the left trigger: the command menu's Toggle Clear, user 2026-12-11) as Zoom's key:
      // right click toggles Clear there (inventory.cpp CommandPad)
      {336, 170, 25, 28, "Zoom", 0},
      // the sticks, a ring with arrows (2026-12-09): the left one the movement keys, the right one the mouse
      {110, 34, 28, 35, nullptr, kMouseVertical},              // R, up
      {137, 34, 27, 35, "Move Forward", 'W'},               // L, up
      {66, 61, 43, 26, "Move Left", 'A', 1.0f, "Move Right", 'D'},  // L, left and right
      {110, 69, 28, 33, nullptr, kMouseVertical},              // R, down
      {137, 69, 27, 33, "Move Back", 'S'},                  // L, down
      {66, 87, 43, 27, nullptr, kMouseHorizontal}}},           // R, left and right
};

const gp::Color kCap(255, 28, 31, 24);      // key face
const gp::Color kEdge(255, 214, 214, 190);  // key rim, text
const gp::Color kLit(255, 150, 196, 84);    // the mouse button meant

// the action's first key, else its second; 0 unbound
uint16_t KeyOf(const char* action) {
    const auto& actions = app::kGame.key_actions;
    const auto& keys = app::Get().keys;
    for (size_t i = 0; i < actions.size() && i < keys.size(); i++)
        if (std::strcmp(actions[i].name, action) == 0) return keys[i][0] ? keys[i][0] : keys[i][1];
    return 0;
}

// a key's name as short as a cap holds it
std::wstring Label(uint16_t key) {
    std::string n = input::KeyName(key);
    auto drop = [&](const char* prefix) {
        if (n.rfind(prefix, 0) == 0) n = n.substr(std::strlen(prefix));
    };
    drop("LEFT ");
    drop("RIGHT ");
    if (n == "MOUSE 4") n = "M4";
    if (n == "MOUSE 5") n = "M5";
    if (n == "BACKSPACE") n = "BKSP";
    if (n == "CAPS LOCK") n = "CAPS";
    if (n == "PAGE UP") n = "PGUP";
    if (n == "PAGE DOWN") n = "PGDN";
    if (n == "DELETE") n = "DEL";
    if (n == "INSERT") n = "INS";
    if (n == "ESCAPE") n = "ESC";
    if (n == "RETURN") n = "ENTER";
    if (key == VK_UP) return L"\x2191";  // the arrow keys as arrows
    if (key == VK_DOWN) return L"\x2193";
    if (key == VK_LEFT) return L"\x2190";
    if (key == VK_RIGHT) return L"\x2192";
    std::wstring w;
    for (char c : n) w += wchar_t(uint8_t(c));
    return w;
}

void RoundRect(gp::GraphicsPath& p, float x, float y, float w, float h, float r) {
    p.AddArc(x, y, 2 * r, 2 * r, 180, 90);
    p.AddArc(x + w - 2 * r, y, 2 * r, 2 * r, 270, 90);
    p.AddArc(x + w - 2 * r, y + h - 2 * r, 2 * r, 2 * r, 0, 90);
    p.AddArc(x, y + h - 2 * r, 2 * r, 2 * r, 90, 90);
    p.CloseFigure();
}

// a key cap with its label in a cell of size s at (x, y)
void Key(gp::Graphics& g, float x, float y, float s, const std::wstring& label) {
    float m = s * 0.06f;
    gp::SolidBrush face(kCap), text(kEdge);
    gp::Pen rim(kEdge, s * 0.06f);
    gp::GraphicsPath cap;
    RoundRect(cap, x + m, y + m, s - 2 * m, s - 2 * m, s * 0.16f);
    g.FillPath(&face, &cap);
    g.DrawPath(&rim, &cap);
    if (label.empty()) return;
    // the largest bold type that fits the face
    gp::FontFamily family(L"Arial");
    float box = s - 4 * m, size = s * 0.62f;
    gp::StringFormat fmt;
    fmt.SetAlignment(gp::StringAlignmentCenter);
    fmt.SetLineAlignment(gp::StringAlignmentCenter);
    for (; size > 4; size *= 0.9f) {
        gp::Font font(&family, size, gp::FontStyleBold, gp::UnitPixel);
        gp::RectF fit;
        g.MeasureString(label.c_str(), -1, &font, gp::PointF(0, 0), &fmt, &fit);
        if (fit.Width <= box) break;
    }
    gp::Font font(&family, size, gp::FontStyleBold, gp::UnitPixel);
    g.DrawString(label.c_str(), -1, &font, gp::RectF(x, y + s * 0.02f, s, s), &fmt, &text);
}

enum class MouseButton { None, Left, Right, Middle, Wheel };

// a mouse with one button lit
void Mouse(gp::Graphics& g, float x, float y, float s, MouseButton button) {
    float w = s * 0.56f, h = s * 0.84f, mx = x + (s - w) / 2, my = y + (s - h) / 2, r = w * 0.45f;
    gp::SolidBrush face(kCap), lit(kLit);
    gp::Pen rim(kEdge, s * 0.06f), thin(kEdge, s * 0.04f);
    gp::GraphicsPath body;
    RoundRect(body, mx, my, w, h, r);
    g.FillPath(&face, &body);
    float split = my + h * 0.42f;
    g.SetClip(&body);
    if (button == MouseButton::Left) g.FillRectangle(&lit, mx, my, w / 2, split - my);
    if (button == MouseButton::Right) g.FillRectangle(&lit, mx + w / 2, my, w / 2, split - my);
    g.ResetClip();
    g.DrawPath(&rim, &body);
    g.DrawLine(&thin, mx, split, mx + w, split);
    g.DrawLine(&thin, mx + w / 2, my, mx + w / 2, split);
    gp::RectF wheel(mx + (w - w * 0.2f) / 2, my + h * 0.12f, w * 0.2f, h * 0.2f);
    bool wheel_lit = button == MouseButton::Middle || button == MouseButton::Wheel;
    g.FillRectangle(wheel_lit ? static_cast<gp::Brush*>(&lit) : &face, wheel);
    g.DrawRectangle(&thin, wheel);
}

// the mouse moved up and down or side to side: a smaller mouse with an arrow at each end
void MouseMove(gp::Graphics& g, float x, float y, float s, bool vertical) {
    float m = s * 0.7f, a = s * 0.13f;
    Mouse(g, x + (s - m) / 2, y + (s - m) / 2, m, MouseButton::None);
    gp::SolidBrush brush(kEdge);
    float cx = x + s / 2, cy = y + s / 2, e = s / 2 - a * 0.1f;
    auto arrow = [&](float dx, float dy) {  // a triangle pointing (dx, dy) out from the middle, its tip at the edge
        float tx = cx + dx * e, ty = cy + dy * e, bx = tx - dx * a, by = ty - dy * a;
        gp::PointF p[3] = {{tx, ty}, {bx - dy * a, by - dx * a}, {bx + dy * a, by + dx * a}};
        g.FillPolygon(&brush, p, 3);
    };
    if (vertical) {
        arrow(0, -1);
        arrow(0, 1);
    } else {
        arrow(-1, 0);
        arrow(1, 0);
    }
}

// The keyboard and mouse picture in place of the controller (2026-12-09, the user's choice over keys on the
// controller's shape). It is drawn in the atlas's picture box (0,0 to 270,203, texels), so the game still puts it
// where the controller went. The tutorial lays highlights over the controller's buttons; KeyboardQuads moves each
// one onto the key bound to that button's action. Layout in texels:
//   the keyboard's left half, Esc to Space, every default binding on it, a key 22 texels apart (20 across)
//   the mouse at the right
struct KbKey {
    uint16_t vk;
    float x, row, w;  // in key widths from the left, rows from the top
};
const KbKey kKeyboard[] = {
    {VK_ESCAPE, 0, 0, 1}, {'1', 1.5f, 0, 1}, {'2', 2.5f, 0, 1}, {'3', 3.5f, 0, 1}, {'4', 4.5f, 0, 1},
    {'5', 5.5f, 0, 1}, {'6', 6.5f, 0, 1},
    {VK_TAB, 0, 1, 1.5f}, {'Q', 1.5f, 1, 1}, {'W', 2.5f, 1, 1}, {'E', 3.5f, 1, 1}, {'R', 4.5f, 1, 1},
    {'T', 5.5f, 1, 1}, {'Y', 6.5f, 1, 1},
    {VK_CAPITAL, 0, 2, 1.75f}, {'A', 1.75f, 2, 1}, {'S', 2.75f, 2, 1}, {'D', 3.75f, 2, 1}, {'F', 4.75f, 2, 1},
    {'G', 5.75f, 2, 1}, {'H', 6.75f, 2, 1},
    {VK_LSHIFT, 0, 3, 2.25f}, {'Z', 2.25f, 3, 1}, {'X', 3.25f, 3, 1}, {'C', 4.25f, 3, 1}, {'V', 5.25f, 3, 1},
    {'B', 6.25f, 3, 1}, {'N', 7.25f, 3, 1},
    {VK_LCONTROL, 0, 4, 1.25f}, {VK_LWIN, 1.25f, 4, 1.25f}, {VK_LMENU, 2.5f, 4, 1.25f}, {VK_SPACE, 3.75f, 4, 3.75f},
};
constexpr float kKbX = 6, kKbY = 47, kKbUnit = 22, kKbGap = 2;  // texels
// the mouse: its square (Mouse draws the body 0.56 across, 0.84 down, in the middle) and the points a highlight goes to
constexpr float kMsX = 177, kMsY = 56, kMsSize = 96;
constexpr float kMsW = kMsSize * 0.56f, kMsH = kMsSize * 0.84f;
constexpr float kMsLeft = kMsX + (kMsSize - kMsW) / 2, kMsTop = kMsY + (kMsSize - kMsH) / 2;

struct Point {
    float x, y;
};
Point MouseLeft() { return {kMsLeft + kMsW * 0.25f, kMsTop + kMsH * 0.21f}; }
Point MouseRight() { return {kMsLeft + kMsW * 0.75f, kMsTop + kMsH * 0.21f}; }
Point MouseWheel() { return {kMsLeft + kMsW * 0.5f, kMsTop + kMsH * 0.22f}; }
Point MouseBody() { return {kMsLeft + kMsW * 0.5f, kMsTop + kMsH * 0.7f}; }

// a key's box in texels
gp::RectF KeyBox(const KbKey& k) {
    return {kKbX + k.x * kKbUnit, kKbY + k.row * kKbUnit, k.w * kKbUnit - kKbGap, kKbUnit - kKbGap};
}

uint16_t KeyOf(const char* action);

// The bound keys the keyboard's left half lacks (arrows, Enter, the numpad, mouse 4 and 5): a row of their own under
// it, so a highlight for their action has a key to go to (the user, 2026-12-09). Each action's key in order, once
// each, at most kExtraMax; empty when every key is on the left half
constexpr int kExtraMax = 8;
constexpr float kExtraY = kKbY + 5 * kKbUnit + 6, kExtraW = 1.25f;  // texels; slot width in keys
bool OnLeftHalf(uint16_t vk);
std::vector<uint16_t> ExtraKeys() {
    std::vector<uint16_t> out;
    for (const auto& action : app::kGame.key_actions) {
        uint16_t k = KeyOf(action.name);
        bool mouse = k == VK_LBUTTON || k == VK_RBUTTON || k == VK_MBUTTON || k == input::kWheel ||
                     k == input::kWheelUp || k == input::kWheelDown;
        if (!k || mouse || OnLeftHalf(k) || std::find(out.begin(), out.end(), k) != out.end()) continue;
        if (int(out.size()) < kExtraMax) out.push_back(k);
    }
    return out;
}
gp::RectF ExtraBox(size_t i) {
    return {kKbX + float(i) * kExtraW * kKbUnit, kExtraY, kExtraW * kKbUnit - kKbGap, kKbUnit - kKbGap};
}

uint16_t LeftKey(uint16_t vk) {  // either side's Shift, Ctrl, Alt as the left one
    return vk == VK_SHIFT || vk == VK_RSHIFT ? VK_LSHIFT : vk == VK_CONTROL || vk == VK_RCONTROL ? VK_LCONTROL
           : vk == VK_MENU || vk == VK_RMENU ? VK_LMENU : vk;
}
bool OnLeftHalf(uint16_t vk) {
    vk = LeftKey(vk);
    for (const KbKey& k : kKeyboard)
        if (k.vk == vk) return true;
    return false;
}

// where a key (or mouse button) is on the picture; false when it is not on it
// its box (texels): a key's cap, a mouse button a small square on it
bool BoxOf(uint16_t vk, gp::RectF& out) {
    if (vk && !OnLeftHalf(vk)) {
        auto extra = ExtraKeys();
        for (size_t i = 0; i < extra.size(); i++)
            if (extra[i] == vk) {
                out = ExtraBox(i);
                return true;
            }
    }
    auto around = [&](Point p) {
        out = {p.x - 9, p.y - 9, 18, 18};
        return true;
    };
    switch (vk) {
        case VK_LBUTTON: return around(MouseLeft());
        case VK_RBUTTON: return around(MouseRight());
        case VK_MBUTTON:
        case input::kWheel:
        case input::kWheelUp:
        case input::kWheelDown: return around(MouseWheel());
    }
    vk = LeftKey(vk);
    for (const KbKey& k : kKeyboard)
        if (k.vk == vk) {
            out = KeyBox(k);
            return true;
        }
    return false;
}

bool PointOf(uint16_t vk, Point& out) {
    gp::RectF r;
    if (!BoxOf(vk, r)) return false;
    out = {r.X + r.Width / 2, r.Y + r.Height / 2};
    return true;
}

// a key cap of any shape, its label fitted; a key no action uses is dimmed
void KeyCap(gp::Graphics& g, gp::RectF r, const std::wstring& label, bool used) {
    float s = std::min(r.Width, r.Height), m = s * 0.05f;
    gp::Color face = used ? kCap : gp::Color(200, 28, 31, 24);
    gp::Color edge = used ? kEdge : gp::Color(150, 214, 214, 190);
    gp::SolidBrush brush(face), text(edge);
    gp::Pen rim(edge, s * 0.06f);
    gp::GraphicsPath cap;
    RoundRect(cap, r.X + m, r.Y + m, r.Width - 2 * m, r.Height - 2 * m, s * 0.16f);
    g.FillPath(&brush, &cap);
    g.DrawPath(&rim, &cap);
    gp::FontFamily family(L"Arial");
    gp::StringFormat fmt;
    fmt.SetAlignment(gp::StringAlignmentCenter);
    fmt.SetLineAlignment(gp::StringAlignmentCenter);
    float size = s * 0.55f, room = r.Width - 4 * m;
    for (; size > 4; size *= 0.9f) {
        gp::Font font(&family, size, gp::FontStyleBold, gp::UnitPixel);
        gp::RectF fit;
        g.MeasureString(label.c_str(), -1, &font, gp::PointF(0, 0), &fmt, &fit);
        if (fit.Width <= room) break;
    }
    gp::Font font(&family, size, gp::FontStyleBold, gp::UnitPixel);
    g.DrawString(label.c_str(), -1, &font, gp::RectF(r.X, r.Y + s * 0.02f, r.Width, r.Height), &fmt, &text);
}

bool KeyUsed(uint16_t vk) {
    for (const auto& pair : app::Get().keys)
        for (uint16_t k : pair) {
            uint16_t a = k == VK_SHIFT || k == VK_RSHIFT ? VK_LSHIFT : k == VK_CONTROL || k == VK_RCONTROL ? VK_LCONTROL
                         : k == VK_MENU || k == VK_RMENU ? VK_LMENU : k;
            if (k && a == vk) return true;
        }
    return false;
}

// the keyboard and mouse at scale k (texels to pixels), the picture box's corner at (x, y) in pixels
void KeyboardPicture(gp::Graphics& g, float x, float y, float k) {
    for (const KbKey& key : kKeyboard) {
        gp::RectF r = KeyBox(key);
        r = {x + r.X * k, y + r.Y * k, r.Width * k, r.Height * k};
        std::wstring label = key.vk == VK_LWIN ? L"WIN" : key.vk == VK_LMENU ? L"ALT" : key.vk == VK_SPACE ? L"SPACE"
                             : Label(key.vk);
        KeyCap(g, r, label, KeyUsed(key.vk));
    }
    auto extra = ExtraKeys();
    for (size_t i = 0; i < extra.size(); i++) {
        gp::RectF r = ExtraBox(i);
        KeyCap(g, {x + r.X * k, y + r.Y * k, r.Width * k, r.Height * k}, Label(extra[i]), true);
    }
    Mouse(g, x + kMsX * k, y + kMsY * k, kMsSize * k, MouseButton::None);
}

// one key or mouse button filling a square of size s
void Draw(gp::Graphics& g, float x, float y, float s, uint16_t key) {
    switch (key) {
        case kMouseVertical: return MouseMove(g, x, y, s, true);
        case kMouseHorizontal: return MouseMove(g, x, y, s, false);
        case VK_LBUTTON: return Mouse(g, x, y, s, MouseButton::Left);
        case VK_RBUTTON: return Mouse(g, x, y, s, MouseButton::Right);
        case VK_MBUTTON: return Mouse(g, x, y, s, MouseButton::Middle);
        case input::kWheel:
        case input::kWheelUp:
        case input::kWheelDown: return Mouse(g, x, y, s, MouseButton::Wheel);
    }
    Key(g, x, y, s, Label(key));
}

bool PngEncoder(CLSID& out) {
    UINT n = 0, bytes = 0;
    gp::GetImageEncodersSize(&n, &bytes);
    std::vector<uint8_t> buf(bytes);
    auto* codecs = reinterpret_cast<gp::ImageCodecInfo*>(buf.data());
    if (!bytes || gp::GetImageEncoders(n, bytes, codecs) != gp::Ok) return false;
    for (UINT i = 0; i < n; i++)
        if (std::wcscmp(codecs[i].MimeType, L"image/png") == 0) {
            out = codecs[i].Clsid;
            return true;
        }
    return false;
}

fs::path PackDir() { return app::ExeDir() / "textures" / "replacement"; }
fs::path Source(const Sheet& s) { return PackDir() / "@kbsrc" / (std::string(s.stem) + "_source.png"); }

// The HUD texture's team panel frame (texels 0..226 x 290..342, a trapezoid with a lip at its bottom left that joins
// the player's panel at 4:3): its left half made the mirror of its right half about texel 120 (the frame's middle:
// the corner brackets mirror onto each other), so the panel centred on a wide frame has two like ends and no lip
// (team_panel.cpp; user, 2026-12-10)
constexpr uint64_t kHudSheet = 0x2e7cefbe3310b822ull;
constexpr int kFrameTop = 290, kFrameBottom = 343, kFrameAxis = 120, kFrameRight = 226;

void MirrorFrame(uint8_t* px, int stride) {
    // the right end's nub first: two texels out past its edge (columns 225..226, rows 333..340), mirrored it stood out as
    // a bump at the left end over a lamp (user, 2026-12-10); cleared from both
    for (int y = 333 * kScale; y < 341 * kScale; y++)
        std::memset(px + y * stride + (kFrameRight - 1) * kScale * 4, 0, size_t(2 * kScale * 4));
    for (int y = kFrameTop * kScale; y < kFrameBottom * kScale; y++) {
        uint8_t* row = px + y * stride;
        for (int x = 0; x < kFrameAxis * kScale; x++) {
            int from = (2 * kFrameAxis + 1) * kScale - 1 - x;  // the mirrored texel's, its 4x block reversed
            if (from >= (kFrameRight + 1) * kScale) std::memset(row + x * 4, 0, 4);  // past the frame: clear
            else std::memcpy(row + x * 4, row + from * 4, 4);
        }
    }
}

// the sheet at 4x with its cells drawn as keys (keys[i] for its cells[i]: the key, a second one beside it << 16; 0
// left as the game's) into group; frame: the team panel frame mirrored (MirrorFrame)
bool Write(const Sheet& s, const char* group, const std::vector<uint32_t>& keys, bool frame = false) {
    static ULONG_PTR token = 0;
    if (!token) {
        gp::GdiplusStartupInput in;
        if (gp::GdiplusStartup(&token, &in, nullptr) != gp::Ok) return false;
    }
    CLSID png;
    if (!PngEncoder(png)) return false;
    gp::Bitmap src(Source(s).c_str());
    if (src.GetLastStatus() != gp::Ok || int(src.GetWidth()) != s.w || int(src.GetHeight()) != s.h) return false;
    const int w = s.w * kScale, h = s.h * kScale;
    gp::Bitmap bmp(w, h, PixelFormat32bppARGB);
    {
        // an exact copy at 4x, each texel a 4 x 4 block: any blending changed GR2's atlas panels (brighter, striped)
        gp::Rect all(0, 0, s.w, s.h), big(0, 0, w, h);
        gp::BitmapData in{}, out{};
        if (src.LockBits(&all, gp::ImageLockModeRead, PixelFormat32bppARGB, &in) != gp::Ok) return false;
        if (bmp.LockBits(&big, gp::ImageLockModeWrite, PixelFormat32bppARGB, &out) != gp::Ok) {
            src.UnlockBits(&in);
            return false;
        }
        for (int oy = 0; oy < h; oy++) {
            const uint8_t* src_row = static_cast<const uint8_t*>(in.Scan0) + (oy / kScale) * in.Stride;
            uint8_t* row = static_cast<uint8_t*>(out.Scan0) + oy * out.Stride;
            for (int ox = 0; ox < w; ox++) std::memcpy(row + ox * 4, src_row + (ox / kScale) * 4, 4);
        }
        if (frame && s.key == kHudSheet) MirrorFrame(static_cast<uint8_t*>(out.Scan0), out.Stride);
        bmp.UnlockBits(&out);
        src.UnlockBits(&in);
        gp::Graphics g(&bmp);
        g.SetSmoothingMode(gp::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(gp::TextRenderingHintAntiAliasGridFit);
        g.SetCompositingMode(gp::CompositingModeSourceCopy);
        gp::SolidBrush clear(gp::Color(0, 0, 0, 0));
        for (size_t i = 0; i < s.cells.size(); i++) {
            const Cell& c = s.cells[i];
            if (keys[i]) g.FillRectangle(&clear, c.x * kScale, c.y * kScale, c.w * kScale, c.h * kScale);
        }
        g.SetCompositingMode(gp::CompositingModeSourceOver);
        for (size_t i = 0; i < s.cells.size(); i++) {
            const Cell& c = s.cells[i];
            uint16_t first = uint16_t(keys[i]), second = uint16_t(keys[i] >> 16);
            if (!first) continue;
            float cx = c.x * kScale, cy = c.y * kScale, cw = c.w * kScale, ch = c.h * kScale;
            if (first == kKeyboardPicture) {  // (its second half: the bindings' hash, to redraw on a change)
                KeyboardPicture(g, cx, cy, float(kScale));
                continue;
            }
            if (second) {  // two square keys side by side, each in its half
                float side = std::min(ch, cw / 2) * c.size;
                Draw(g, cx + (cw / 2 - side) / 2, cy + (ch - side) / 2, side, first);
                Draw(g, cx + cw / 2 + (cw / 2 - side) / 2, cy + (ch - side) / 2, side, second);
                continue;
            }
            float side = std::min(cw, ch) * c.size;  // a square key in the middle of the cell
            Draw(g, cx + (cw - side) / 2, cy + (ch - side) / 2, side, first);
        }
    }
    fs::path dir = PackDir() / (std::string("@") + group);
    std::error_code ec;
    fs::create_directories(dir, ec);
    fs::path file = dir / (std::string(s.stem) + "_" + group + ".png");
    // encoded in memory and written only when it differs: each run draws every sheet again once its texture is seen,
    // and a rewritten file has the pack listed again, every image decoded again, the game's own texture drawn till
    // then (the tutorial's controller flickered in two seconds into the first message; user, 2026-12-09)
    IStream* mem = nullptr;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &mem))) return false;
    bool ok = bmp.Save(mem, &png, nullptr) == gp::Ok;
    std::vector<char> bytes;
    HGLOBAL hg = nullptr;
    if (ok && SUCCEEDED(GetHGlobalFromStream(mem, &hg))) {
        STATSTG st{};
        mem->Stat(&st, STATFLAG_NONAME);
        const char* p = static_cast<const char*>(GlobalLock(hg));
        if (p) bytes.assign(p, p + size_t(st.cbSize.QuadPart));
        GlobalUnlock(hg);
    }
    mem->Release();
    if (!ok || bytes.empty()) return false;
    {
        std::ifstream in(file, std::ios::binary);
        std::vector<char> old((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (old == bytes) return true;
    }
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out.write(bytes.data(), std::streamsize(bytes.size()));
    return bool(out);
}

// the texture maker: the player's own texture, as it is, kept to draw from
bool KeepSource(const uint8_t* bgra, uint32_t w, uint32_t h, std::vector<uint8_t>& out, uint32_t& ow, uint32_t& oh) {
    out.assign(bgra, bgra + size_t(w) * h * 4);
    ow = w;
    oh = h;
    return true;
}

constexpr size_t kCount = std::size(kSheets);
std::vector<uint32_t> g_drawn_play[kCount];  // the play keys each sheet's @kbplay shows
bool g_drawn_menu[kCount] = {};
std::atomic<bool> g_busy{false};
std::atomic<bool> g_keyboard_picture{false};  // the keyboard picture is shown (keyboard in play, the sheet drawn)

// The controller's parts on its picture (texels, measured from the tutorial's highlights, F9 2026-12-09) and the
// action each stands for. A stick's arrows go round the movement keys or the mouse; its big glow is its press.
struct Part {
    float x, y;
    const char* action;  // null: the left stick (the movement keys) or the right one (the mouse)
    const char* press;   // a stick's press
};
const Part kParts[] = {
    {64, 63, nullptr, "Posture"},             // left stick
    {168, 106, nullptr, "Zoom"},              // right stick
    {205, 83, "Action / Select", nullptr},    // A
    {225, 64, "Heat Vision", nullptr},        // B
    {186, 64, "Reload", nullptr},             // X
    {205, 44, "Night Vision", nullptr},       // Y
    {227, 97, "Team Hold", nullptr},          // Black
    {209, 116, "Go Code Zulu", nullptr},      // White
    // the D-pad, each way its own action (its arrows measured at 97,94 and 97,120; left and right beside them)
    {97, 94, "Open Door Slowly", nullptr},    // up
    {97, 120, "Close Door Slowly", nullptr},  // down
    {83, 107, "Peek Left", nullptr},          // left
    {111, 107, "Peek Right", nullptr},        // right
    {51, 107, "Pause Menu", nullptr},         // Start
    {37, 91, "Map", nullptr},                 // Back
    {15, 14, "Switch Weapon", nullptr},       // left trigger
    {257, 14, "Fire", nullptr},               // right trigger
};

// where a part's highlight goes on the keyboard picture; false: nowhere (its key is not on the picture)
bool Target(const Part& part, bool press, Point& out) {
    if (part.action) return PointOf(KeyOf(part.action), out);
    if (press) return PointOf(KeyOf(part.press), out);
    if (part.x > 120) {  // the right stick: the mouse
        out = MouseBody();
        return true;
    }
    // the left stick: the middle of the movement keys
    const char* moves[] = {"Move Forward", "Move Back", "Move Left", "Move Right"};
    Point sum{0, 0};
    for (const char* m : moves) {
        Point p;
        if (!PointOf(KeyOf(m), p)) return false;
        sum.x += p.x / 4;
        sum.y += p.y / 4;
    }
    out = sum;
    return true;
}

}  // namespace

// GameInfo::canvas_quads (render thread): with the keyboard picture up, the tutorial's highlights laid over the
// controller's buttons (in the same draw as the picture) each moved onto its key. The picture is the piece whose
// texture box is the atlas's picture box; a piece over it is placed by the part nearest it, moved by that part's
// distance to its key so a stick's arrows stay round it; one with no key on the picture, and the L and R letter caps
// over the triggers, are hidden (the mouse shows them)
void KeyboardQuads(float* v, uint32_t count, uint32_t floats, int uv, const uint32_t* idx, uint32_t nidx,
                   const float m[16]) {
    if (!g_keyboard_picture.load() || uv < 0 || m[0] == 0 || m[5] == 0) return;
    // pieces: the triangles, joined by shared vertices
    uint32_t tris = nidx ? nidx / 3 : count / 3;
    if (!tris || tris > 512) return;
    auto vertex = [&](uint32_t t, int c) { return nidx ? idx[t * 3 + c] : t * 3 + uint32_t(c); };
    std::vector<uint32_t> parent(count);
    for (uint32_t i = 0; i < count; i++) parent[i] = i;
    auto find = [&](uint32_t i) {
        while (parent[i] != i) i = parent[i] = parent[parent[i]];
        return i;
    };
    for (uint32_t t = 0; t < tris; t++)
        for (int c = 1; c < 3; c++) {
            uint32_t a = vertex(t, 0), b = vertex(t, c);
            if (a < count && b < count) parent[find(b)] = find(a);
        }
    // and vertices at the same place with the same texel: a plain list's quad is two triangles sharing two corners
    // (taken apart, the picture's second half went as a highlight, the picture cut along its diagonal; user, 2026-12-09)
    for (uint32_t i = 0; i < count; i++)
        for (uint32_t j = i + 1; j < count; j++) {
            const float *p = v + size_t(i) * floats, *q = v + size_t(j) * floats;
            if (std::fabs(p[0] - q[0]) < 1e-3f && std::fabs(p[1] - q[1]) < 1e-3f && std::fabs(p[uv] - q[uv]) < 1e-5f &&
                std::fabs(p[uv + 1] - q[uv + 1]) < 1e-5f)
                parent[find(j)] = find(i);
        }
    struct Piece {
        float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;  // clip space
        float u0 = 1e30f, v0 = 1e30f, u1 = -1e30f, v1 = -1e30f;  // texels
    };
    std::vector<int> piece_of(count, -1);
    std::vector<Piece> pieces;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t r = find(i);
        if (piece_of[r] < 0) {
            piece_of[r] = int(pieces.size());
            pieces.emplace_back();
        }
        piece_of[i] = piece_of[r];
        const float* p = v + size_t(i) * floats;
        float cx = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12], cy = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
        float tu = p[uv] * 512, tv = p[uv + 1] * 256;
        Piece& q = pieces[size_t(piece_of[i])];
        q.x0 = std::min(q.x0, cx), q.x1 = std::max(q.x1, cx), q.y0 = std::min(q.y0, cy), q.y1 = std::max(q.y1, cy);
        q.u0 = std::min(q.u0, tu), q.u1 = std::max(q.u1, tu), q.v0 = std::min(q.v0, tv), q.v1 = std::max(q.v1, tv);
    }
    // the picture: its texture box is the atlas's picture box (1,0 to 270,203)
    const Piece* pic = nullptr;
    for (const Piece& q : pieces)
        if (std::fabs(q.u0 - 1) < 2 && std::fabs(q.v0) < 2 && std::fabs(q.u1 - 270) < 2 && std::fabs(q.v1 - 203) < 2) pic = &q;
    if (!pic) return;
    const float px0 = pic->x0, px1 = pic->x1, py0 = pic->y0, py1 = pic->y1;
    const float tx = 269 / (px1 - px0), ty = 203 / (py1 - py0);  // texels per clip unit
    std::vector<float> dx(pieces.size(), 0), dy(pieces.size(), 0);
    std::vector<float> grow(pieces.size(), 1);  // a moved piece's size, about its middle
    std::vector<bool> hide(pieces.size(), false), touched(pieces.size(), false);
    // a piece made a glow over a key: its clip box
    std::vector<bool> glow(pieces.size(), false);
    std::vector<float> gx0(pieces.size()), gy0(pieces.size()), gx1(pieces.size()), gy1(pieces.size());
    for (size_t i = 0; i < pieces.size(); i++) {
        const Piece& q = pieces[i];
        if (&q == pic) continue;
        float cx = (q.x0 + q.x1) / 2, cy = (q.y0 + q.y1) / 2;
        if (cx < px0 || cx > px1 || cy < py0 || cy > py1) continue;  // not over the picture (the skip prompt)
        touched[i] = true;
        if (q.v1 < 30 && q.u0 >= 315) {  // a letter cap (the triggers' L and R)
            hide[i] = true;
            continue;
        }
        float ax = 1 + (cx - px0) * tx, ay = (py1 - cy) * ty;
        const Part* best = nullptr;
        float best_d = 45 * 45;
        for (const Part& part : kParts) {
            float d = (part.x - ax) * (part.x - ax) + (part.y - ay) * (part.y - ay);
            if (d < best_d) best_d = d, best = &part;
        }
        bool press = q.u0 >= 470 && q.v0 >= 215;  // the big glow
        if (best && !(best == &kParts[1] && !press)) {
            // every highlight a key sized glow on its key: moved as they were, the big stick press glow swamped C and
            // the D-pad's arrows hid Q and E (the user, 2026-12-09); the left stick's arrows each the key moving that
            // way. Only the right stick's arrows stay as they are, round the mouse
            float ox = ax - best->x, oy = ay - best->y;
            const char* way = std::fabs(ox) > std::fabs(oy) ? (ox < 0 ? "Move Left" : "Move Right")
                                                            : (oy < 0 ? "Move Forward" : "Move Back");
            const char* action = best == &kParts[0] && !press ? way : best->action ? best->action : best->press;
            uint16_t key = KeyOf(action);
            if (key == input::kWheelUp || key == input::kWheelDown) {
                // the wheel turned: the D-pad's arrow kept, above the wheel for up, below for down (a glow read as
                // the middle button; the user, 2026-12-09)
                Point w = MouseWheel();
                // drawn bigger (the D-pad's are 7 by 9 texels: lost on the mouse, user): up over the mouse's top,
                // down on its body under the wheel
                float to_y = key == input::kWheelUp ? kMsTop - 11 : w.y + 22;
                grow[i] = 2.2f;
                dx[i] = (w.x - ax) / tx;
                dy[i] = -(to_y - ay) / ty;
                continue;
            }
            gp::RectF r;
            if (!BoxOf(KeyOf(action), r)) {
                hide[i] = true;
                continue;
            }
            glow[i] = true;
            gx0[i] = px0 + (r.X - 3 - 1) / tx, gx1[i] = px0 + (r.GetRight() + 3 - 1) / tx;
            gy1[i] = py1 - (r.Y - 3) / ty, gy0[i] = py1 - (r.GetBottom() + 3) / ty;
            continue;
        }
        Point to;
        if (!best || !Target(*best, press, to)) {
            hide[i] = true;
            continue;
        }
        dx[i] = (to.x - best->x) / tx;
        dy[i] = -(to.y - best->y) / ty;
    }
    for (uint32_t i = 0; i < count; i++) {
        size_t k = size_t(piece_of[i]);
        if (!touched[k]) continue;
        float* p = v + size_t(i) * floats;
        if (glow[k]) {  // stretched over the key, its texture the glow the tutorial puts on a button (309,238 to 325,254)
            const Piece& q = pieces[k];
            float cx = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12], cy = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
            float fx = q.x1 > q.x0 ? (cx - q.x0) / (q.x1 - q.x0) : 0, fy = q.y1 > q.y0 ? (cy - q.y0) / (q.y1 - q.y0) : 0;
            float fu = q.u1 > q.u0 ? (p[uv] * 512 - q.u0) / (q.u1 - q.u0) : 0;
            float fv = q.v1 > q.v0 ? (p[uv + 1] * 256 - q.v0) / (q.v1 - q.v0) : 0;
            p[0] += (gx0[k] + fx * (gx1[k] - gx0[k]) - cx) / m[0];
            p[1] += (gy0[k] + fy * (gy1[k] - gy0[k]) - cy) / m[5];
            p[uv] = (309 + fu * 16) / 512;
            p[uv + 1] = (238 + fv * 16) / 256;
            continue;
        }
        if (hide[k]) {  // collapsed onto one corner: nothing drawn
            const float* first = v + size_t(find(i)) * floats;
            p[0] = first[0];
            p[1] = first[1];
            continue;
        }
        const Piece& q = pieces[k];
        float cx = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12], cy = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
        float mx = (q.x0 + q.x1) / 2, my = (q.y0 + q.y1) / 2;
        p[0] += ((cx - mx) * (grow[k] - 1) + dx[k]) / m[0];
        p[1] += ((cy - my) * (grow[k] - 1) + dy[k]) / m[5];
    }
}

// mouse.cpp, each update of the player's viewport: the icons kept current, the groups following the device and menus
void KeyIconsFrame(bool menu) {
    static bool added = false;
    if (!added) {
        added = true;
        static std::vector<std::string> files;  // AddMaker keeps the pointers
        files.reserve(kCount);
        for (const Sheet& s : kSheets) {
            files.push_back(std::string("@kbsrc/") + s.stem + "_source.png");
            gpu::texturedumper::AddMaker(s.key, files.back().c_str(), KeepSource);
            gpu::texturedumper::Watch(s.key);  // for the log below
        }
    }
    bool keyboard = !input::UsingPad();
    gpu::texturedumper::SetPackGroup("kbmenu", keyboard && menu);
    gpu::texturedumper::SetPackGroup("kbplay", keyboard && !menu);
    // the team panel centred on a wide frame: the HUD texture with its frame mirrored, over kbplay's and the game's
    static bool over = (gpu::texturedumper::SetPackGroupOver("kbplaywide"), gpu::texturedumper::SetPackGroupOver("padwide"), true);
    (void)over;
    bool trim = !menu && app::Widescreen() && app::Get().team_panel == app::kTeamCentred;
    gpu::texturedumper::SetPackGroup("kbplaywide", keyboard && trim);
    gpu::texturedumper::SetPackGroup("padwide", !keyboard && trim);
    static const size_t picture_sheet = [] {
        for (size_t i = 0; i < kCount; i++)
            if (kSheets[i].key == 0xcd7a73b5343e3184ull) return i;
        return size_t(0);
    }();
    g_keyboard_picture = keyboard && !menu && !g_drawn_play[picture_sheet].empty();
    {  // diagnostic (2026-12-08): which of the sheets the screen draws, and the group in use, logged as it changes
        std::string drawn;
        for (const Sheet& s : kSheets)
            if (gpu::texturedumper::DrawnWithin(s.key, 300)) drawn += std::string(" ") + s.stem;
        std::string group = !keyboard ? "pad" : menu ? "kbmenu" : "kbplay";
        static std::string was;
        if (drawn + group != was) LOGR("key icons: %s, drawn:%s", group.c_str(), drawn.empty() ? " none" : drawn.c_str());
        was = drawn + group;
    }
    static int tick = 0;
    if (g_busy || ++tick % 30) return;  // twice a second
    std::error_code ec;
    for (size_t i = 0; i < kCount; i++) {
        const Sheet& s = kSheets[i];
        std::vector<uint32_t> play, menu_keys;
        for (const Cell& c : s.cells) {
            if (c.action && c.action[0] == '@') {  // the keyboard picture: drawn again whenever any binding changes
                uint32_t hash = 2166136261u;
                for (const auto& pair : app::Get().keys)
                    for (uint16_t k : pair) hash = (hash ^ k) * 16777619u;
                play.push_back(kKeyboardPicture | (hash % 0xFFFFu + 1) << 16);
                menu_keys.push_back(0);
                continue;
            }
            bool moved = c.menu_key == kMouseVertical || c.menu_key == kMouseHorizontal;  // the mouse in both
            uint32_t first = c.action ? KeyOf(c.action) : moved ? c.menu_key : 0;
            uint32_t second = c.action2 ? KeyOf(c.action2) : 0;
            play.push_back(first && (!c.action2 || second) ? first | second << 16 : 0);
            menu_keys.push_back(c.menu_key | uint32_t(c.menu_key2) << 16);
        }
        if (play == g_drawn_play[i] && g_drawn_menu[i]) continue;
        if (!fs::exists(Source(s), ec)) continue;  // not seen yet
        bool do_menu = !g_drawn_menu[i];
        g_drawn_play[i] = play;
        g_drawn_menu[i] = true;
        g_busy = true;
        std::thread([i, play, menu_keys, do_menu] {
            const Sheet& s = kSheets[i];
            bool ok = Write(s, "kbplay", play);
            if (s.key == kHudSheet) {  // the frame mirrored: with the keys, and once as the game's own (padwide)
                ok = Write(s, "kbplaywide", play, true) && ok;
                if (do_menu) ok = Write(s, "padwide", std::vector<uint32_t>(play.size(), 0), true) && ok;
            }
            if (do_menu) ok = Write(s, "kbmenu", menu_keys) && ok;
            LOGR("key icons: %s %s", s.stem, ok ? "drawn" : "not drawn");
            gpu::texturedumper::PackWritten();  // listed now, not at the next level (the first start, 2026-12-14)
            g_busy = false;
        }).detach();
        return;  // one sheet at a time
    }
}

bool KeyboardView(float r[4]);  // freelook.cpp: the keyboard player's view in split screen

// GameInfo::texture_swap. Split screen: the keyboard's sheets only on the keyboard player's view; the other player's
// prompts keep the game's controller icons (user: player 2 on a controller got the keyboard prompts, 2026-12-14). A
// draw is the view's whose height holds its middle (the views are top and bottom halves; box: the 4:3 canvas, clip
// space, y up). One view (not split), or a draw with no box: the group's choice as before
bool KeyIconSwap(uint64_t key, const float box[4], bool boxed) {
    float v[4];
    bool split = KeyboardView(v);
    if (!boxed || !split) return true;
    bool sheet = false;
    for (const Sheet& s : kSheets) sheet = sheet || s.key == key;
    if (!sheet) return true;
    float middle = (box[1] + box[3]) * 0.5f;
    float top = 1.0f - 2.0f * v[1] / 480.0f, bottom = 1.0f - 2.0f * (v[1] + v[3]) / 480.0f;
    return middle <= top && middle >= bottom;
}
