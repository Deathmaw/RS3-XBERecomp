// The F10 settings overlay: a panel with four tabs, each a list of
// rows that step through their values with the arrows, and key rows with two keys apiece. Changes are made to a copy
// and take hold with Apply; Back, Escape or F10 close it without them. Defaults resets the tab shown.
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
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <imgui.h>

#include "app/app.h"
#include "audio/audio.h"
#include "core/input.h"
#include "core/log.h"
#include "core/report.h"

namespace app {

namespace {

std::atomic<bool> g_open{false};
Settings g_draft;          // what the overlay shows and changes; Apply makes it the settings
int g_tab = 0;             // 0 Recomp Settings, 1 Mouse and Keyboard, 2 Controller, 3 Xbox Live
int g_bind_row = -1;       // the key row and slot waiting for a key
int g_bind_slot = 0;
bool g_quit_armed = false;  // Quit Game clicked once: the next click on it closes the game
std::vector<Mode> g_modes;  // read when the overlay opens: a mode list takes a moment to enumerate

ImU32 kPanel = IM_COL32(16, 18, 14, 228);
ImU32 kBorder = IM_COL32(196, 196, 158, 255);
ImU32 kText = IM_COL32(226, 226, 220, 255);
ImU32 kDim = IM_COL32(150, 152, 140, 255);
ImU32 kHeader = IM_COL32(208, 198, 142, 255);
ImU32 kLine = IM_COL32(86, 92, 76, 255);
ImU32 kTabOn = IM_COL32(104, 116, 82, 255);
ImU32 kTabOff = IM_COL32(38, 44, 32, 255);
ImU32 kTabHover = IM_COL32(64, 74, 52, 255);
ImU32 kRowOn = IM_COL32(255, 255, 255, 22);
ImU32 kArrowBox = IM_COL32(44, 50, 38, 255);
ImU32 kArrowHover = IM_COL32(86, 98, 68, 255);
ImU32 kSlot = IM_COL32(56, 66, 44, 255);
ImU32 kSlotOn = IM_COL32(88, 102, 68, 255);
ImU32 kButton = IM_COL32(66, 80, 52, 255);
ImU32 kButtonOn = IM_COL32(96, 112, 74, 255);
ImU32 kPopup = IM_COL32(24, 27, 20, 245);

// GameInfo::overlay_hue: each colour above turned to that hue, its lightness kept and its colour a little stronger
// (the olive is greyish), once
void Theme() {
    static bool done = false;
    if (done || kGame.overlay_hue < 0) return;
    done = true;
    for (ImU32* c : {&kPanel, &kBorder, &kText, &kDim, &kHeader, &kLine, &kTabOn, &kTabOff, &kTabHover, &kArrowBox,
                     &kArrowHover, &kSlot, &kSlotOn, &kButton, &kButtonOn, &kPopup}) {
        ImVec4 v = ImGui::ColorConvertU32ToFloat4(*c);
        float h, s, l;
        ImGui::ColorConvertRGBtoHSV(v.x, v.y, v.z, h, s, l);
        ImGui::ColorConvertHSVtoRGB(kGame.overlay_hue / 360.0f, std::min(s * 1.5f, 1.0f), l, v.x, v.y, v.z);
        *c = ImGui::ColorConvertFloat4ToU32(v);
    }
}

struct Choice {
    uint32_t value;
    std::string label;
};

std::string Upper(std::string s) {
    for (char& c : s) c = char(std::toupper(uint8_t(c)));
    return s;
}

// the window's monitor's modes, widest first, 640x480 and up, each size once
std::vector<Mode> Resolutions() {
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    std::vector<Mode> out;
    if (!GetMonitorInfoW(mon, &mi)) return out;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(mi.szDevice, i, &dm); i++) {
        if (dm.dmPelsWidth < 640 || dm.dmPelsHeight < 480) continue;
        Mode m{dm.dmPelsWidth, dm.dmPelsHeight};
        bool seen = std::any_of(out.begin(), out.end(), [&](const Mode& o) { return o.width == m.width && o.height == m.height; });
        if (!seen) out.push_back(m);
    }
    std::sort(out.begin(), out.end(), [](const Mode& a, const Mode& b) {
        return a.width != b.width ? a.width > b.width : a.height > b.height;
    });
    return out;
}

float Em() { return ImGui::GetFontSize(); }
float RowHeight() { return std::round(Em() * 1.65f); }

void Text(ImDrawList* dl, ImVec2 at, ImU32 color, const std::string& s) { dl->AddText(at, color, s.c_str()); }

void CenteredText(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 color, const std::string& s) {
    ImVec2 size = ImGui::CalcTextSize(s.c_str());
    dl->AddText({std::round((a.x + b.x - size.x) * 0.5f), std::round((a.y + b.y - size.y) * 0.5f)}, color, s.c_str());
}

void Section(const char* name) {
    ImGui::Dummy({0, Em() * 0.5f});
    ImDrawList* dl = ImGui::GetWindowDrawList();
    ImVec2 p = ImGui::GetCursorScreenPos();
    float w = ImGui::GetContentRegionAvail().x;
    float h = Em() * 1.5f;
    Text(dl, {p.x, p.y + (h - Em()) * 0.5f}, kHeader, Upper(name));
    dl->AddLine({p.x, p.y + h}, {p.x + w, p.y + h}, kLine, 1.0f);
    ImGui::Dummy({w, h + Em() * 0.3f});
}

// a tooltip under the mouse, in the overlay's colours
void Tip(const char* text) {
    ImGui::PushStyleColor(ImGuiCol_PopupBg, ImGui::ColorConvertU32ToFloat4(kPopup));
    ImGui::PushStyleColor(ImGuiCol_Border, ImGui::ColorConvertU32ToFloat4(kBorder));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, {Em() * 0.6f, Em() * 0.45f});
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 1.0f);
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(Em() * 24);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

// "(?)" after a row's label, its description in a tooltip while the mouse is on it (only there: shown under the list
// too it was cut off; user 2026-12-07)
void HelpMark(const char* label, const char* hint, ImVec2 row, float h) {
    if (!hint || !*hint) return;
    ImVec2 size = ImGui::CalcTextSize(Upper(label).c_str());
    ImVec2 at{row.x + size.x + Em() * 0.5f, row.y + (h - Em()) * 0.5f};
    ImVec2 mark = ImGui::CalcTextSize("(?)");
    bool over = ImGui::IsMouseHoveringRect(at, {at.x + mark.x, at.y + mark.y}, false) && ImGui::IsWindowHovered();
    ImGui::GetWindowDrawList()->AddText(at, over ? kHeader : kDim, "(?)");
    if (over) Tip(hint);
}

// an arrow box, pointing left or right; true when clicked
bool Arrow(const char* id, ImVec2 at, float size, bool left) {
    ImGui::SetCursorScreenPos(at);
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    bool clicked = ImGui::InvisibleButton(id, {size, size});
    ImGui::PopItemFlag();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(at, {at.x + size, at.y + size}, ImGui::IsItemHovered() ? kArrowHover : kArrowBox);
    float m = size * 0.3f, cy = at.y + size * 0.5f;
    if (left) dl->AddTriangleFilled({at.x + size - m, at.y + m}, {at.x + size - m, at.y + size - m}, {at.x + m, cy}, kText);
    else dl->AddTriangleFilled({at.x + m, at.y + m}, {at.x + m, at.y + size - m}, {at.x + size - m, cy}, kText);
    return clicked;
}

// a row with a value between arrows: -1 or +1 when stepped (the arrows, Left and Right on the row, a click or Enter on
// it steps forward), else 0
int Stepper(const char* label, const std::string& value, const char* hint) {
    ImGui::PushID(label);
    float w = ImGui::GetContentRegionAvail().x, h = RowHeight();
    ImVec2 p = ImGui::GetCursorScreenPos();
    int step = 0;
    if (ImGui::Selectable("##row", false, ImGuiSelectableFlags_AllowOverlap, {w, h})) step = 1;
    bool focused = ImGui::IsItemFocused();
    if (focused && ImGui::IsKeyPressed(ImGuiKey_LeftArrow)) step = -1;
    if (focused && ImGui::IsKeyPressed(ImGuiKey_RightArrow)) step = 1;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    Text(dl, {p.x + Em() * 0.15f, p.y + (h - Em()) * 0.5f}, kText, Upper(label));
    HelpMark(label, hint, {p.x + Em() * 0.15f, p.y}, h);
    float box = std::round(h * 0.78f), top = p.y + (h - box) * 0.5f;
    float right = p.x + w - Em() * 0.15f, left = p.x + w * 0.665f;
    ImVec2 back = ImGui::GetCursorScreenPos();
    if (Arrow("##left", {left, top}, box, true)) step = -1;
    if (Arrow("##right", {right - box, top}, box, false)) step = 1;
    CenteredText(dl, {left + box, p.y}, {right - box, p.y + h}, kText, Upper(value));
    ImGui::SetCursorScreenPos(back);
    ImGui::PopID();
    return step;
}

// steps through choices, at the ends it stops; true when the value changed
bool Cycle(const char* label, uint32_t& value, const std::vector<Choice>& choices, const char* hint) {
    size_t at = 0;
    for (size_t i = 0; i < choices.size(); i++)
        if (choices[i].value == value) at = i;
    int step = Stepper(label, choices.empty() ? "" : choices[at].label, hint);
    if (!step || choices.empty()) return false;
    size_t next = step < 0 ? (at ? at - 1 : 0) : std::min(at + 1, choices.size() - 1);
    if (next == at) return false;
    value = choices[next].value;
    return true;
}

void Toggle(const char* label, bool& value, const char* hint) {
    if (Stepper(label, value ? "On" : "Off", hint)) value = !value;
}

void Slider(const char* label, float& value, float lo, float hi, float step, const char* hint) {
    char text[32];
    std::snprintf(text, sizeof(text), "%.1f", value);
    if (int s = Stepper(label, text, hint)) value = std::clamp(std::round((value + s * step) / step) * step, lo, hi);
}

// a slider of the game's own (GameInfo::values)
void ValueSlider(const GameValue& v, float& value) {
    if (v.toggle) {  // On / Off
        if (Stepper(v.label, value > 0.5f ? "On" : "Off", v.hint)) value = value > 0.5f ? 0.0f : 1.0f;
        return;
    }
    char text[32];
    if (v.names) std::snprintf(text, sizeof(text), "%s", v.names[std::clamp(int(value + 0.5f), int(v.lo), int(v.hi))]);
    else std::snprintf(text, sizeof(text), v.format ? v.format : "%.2f", value);
    if (int s = Stepper(v.label, text, v.hint))
        value = std::clamp(std::round((value + s * v.step) / v.step) * v.step, v.lo, v.hi);
}

// the overlay's own sections: a game slider naming one is listed at its end (GameValuesIn), not in a section of its
// own at the bottom (Ghost Recon 2's Level of Detail under Graphics; user, 2026-11-21)
constexpr const char* kOwnSections[] = {"Display", "Graphics", "Audio", "General"};
bool OwnSection(const char* name) {
    for (const char* own : kOwnSections)
        if (!std::strcmp(own, name)) return true;
    return false;
}
void GameValuesIn(const char* section) {
    Settings& s = g_draft;
    for (size_t i = 0; i < kGame.values.size() && i < s.values.size(); i++) {
        if (std::strcmp(kGame.values[i].section, section)) continue;
        ImGui::PushID(int(1000 + i));
        ValueSlider(kGame.values[i], s.values[i]);
        ImGui::PopID();
    }
}

// a key row: the action and its two keys; a click on a key waits for the next press, a right click or Delete clears
void KeyRow(int row) {
    const input::KeyAction& a = kGame.key_actions[size_t(row)];
    ImGui::PushID(row);
    float w = ImGui::GetContentRegionAvail().x, h = RowHeight();
    ImVec2 p = ImGui::GetCursorScreenPos();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    Text(dl, {p.x + Em() * 0.15f, p.y + (h - Em()) * 0.5f}, kText, Upper(a.name));
    float slot_w = w * 0.215f, gap = Em() * 0.35f, x = p.x + w * 0.53f;
    for (int s = 0; s < 2; s++) {
        ImVec2 at{x + s * (slot_w + gap), p.y + h * 0.08f};
        ImVec2 size{slot_w, h * 0.84f};
        ImGui::SetCursorScreenPos(at);
        ImGui::PushID(s);
        bool waiting = g_bind_row == row && g_bind_slot == s;
        if (ImGui::InvisibleButton("##slot", size, ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight)) {
            if (ImGui::IsMouseReleased(ImGuiMouseButton_Right)) {
                g_draft.keys[size_t(row)][size_t(s)] = 0;
            } else {
                g_bind_row = row;
                g_bind_slot = s;
                input::StartKeyCapture();
            }
        }
        bool on = ImGui::IsItemHovered() || ImGui::IsItemFocused() || waiting;
        if (ImGui::IsItemHovered() && !waiting)
            Tip("Click or Enter, then press a key or mouse button to bind it. Right click or Delete clears it. "
                "Escape cancels.");
        if (ImGui::IsItemFocused() && !waiting && ImGui::IsKeyPressed(ImGuiKey_Delete)) g_draft.keys[size_t(row)][size_t(s)] = 0;
        dl->AddRectFilled(at, {at.x + size.x, at.y + size.y}, on ? kSlotOn : kSlot);
        std::string name = waiting ? "PRESS A KEY" : input::KeyName(g_draft.keys[size_t(row)][size_t(s)]);
        CenteredText(dl, at, {at.x + size.x, at.y + size.y}, waiting ? kHeader : kText, name);
        ImGui::PopID();
    }
    ImGui::SetCursorScreenPos(p);
    ImGui::Dummy({w, h});
    ImGui::PopID();
}

// a key pressed for the waiting slot: taken from any other slot that had it
void FinishBinding() {
    if (g_bind_row < 0) return;
    uint16_t key = 0;
    if (input::TakeCapturedKey(key)) {
        if (key == input::kWheelUp || key == input::kWheelDown) {
            // the wheel either way unless the other way is bound to something else
            bool split = false;
            uint16_t other = key == input::kWheelUp ? input::kWheelDown : input::kWheelUp;
            for (auto& k : g_draft.keys) split |= k[0] == other || k[1] == other;
            if (!split) key = input::kWheel;
        }
        for (auto& k : g_draft.keys)
            for (uint16_t& slot : k)
                if (slot == key) slot = 0;
        g_draft.keys[size_t(g_bind_row)][size_t(g_bind_slot)] = key;
        g_bind_row = -1;
    } else if (!input::CapturingKey()) {
        g_bind_row = -1;  // cancelled
    }
}

void DrawRecomp() {
    Settings& s = g_draft;
    Section("Display");
    uint32_t mode = uint32_t(s.display_mode);
    if (Cycle("Display Mode", mode, {{uint32_t(DisplayMode::Fullscreen), "Fullscreen"},
                                      {uint32_t(DisplayMode::Borderless), "Borderless"},
                                      {uint32_t(DisplayMode::Windowed), "Windowed"}},
              "Borderless fills the monitor without changing its mode; Fullscreen changes the monitor to the "
              "resolution."))
        s.display_mode = DisplayMode(mode);

    // resolutions as one number each: their index in g_modes, past it the desktop
    Mode desktop = Desktop();
    std::vector<Choice> sizes;
    char text[64];
    std::snprintf(text, sizeof(text), "Desktop (%ux%u)", desktop.width, desktop.height);
    sizes.push_back({0, text});
    uint32_t current = 0;
    for (size_t i = 0; i < g_modes.size(); i++) {
        std::snprintf(text, sizeof(text), "%ux%u", g_modes[i].width, g_modes[i].height);
        sizes.push_back({uint32_t(i + 1), text});
        if (s.width == g_modes[i].width && s.height == g_modes[i].height) current = uint32_t(i + 1);
    }
    if (Cycle("Resolution", current, sizes,
              "Borderless always fills the monitor; there the resolution sets how sharp the picture is drawn.")) {
        s.width = current ? g_modes[current - 1].width : 0;
        s.height = current ? g_modes[current - 1].height : 0;
    }

    std::vector<Choice> scales;
    for (uint32_t p : {50u, 75u, 100u, 125u, 150u, 175u, 200u}) scales.push_back({p, std::to_string(p) + "%"});
    Cycle("Render Resolution", s.render_percent, scales,
          "Draws the game at this share of the output resolution. Above 100% is supersampling: sharper, slower.");

    // auto (a settings file that never chose) shows as the list's shape nearest the output's
    uint32_t aspect = s.aspect;
    if (aspect == kAspectAuto) {
        aspect = kAspect4x3;
        if (Widescreen()) {
            const std::pair<uint32_t, float> kShapes[] = {{kAspect16x9, 16.0f / 9.0f}, {kAspect16x10, 1.6f},
                                                          {kAspect21x9, 64.0f / 27.0f}, {kAspect32x9, 32.0f / 9.0f}};
            float best = 1e9f, want = WideAspect();
            for (const auto& [id, shape] : kShapes)
                if (std::fabs(shape - want) < best) best = std::fabs(shape - want), aspect = id;
        }
    }
    if (Cycle("Aspect Ratio", aspect,
              {{kAspect4x3, "4:3 (Original)"}, {kAspect16x10, "16:10"}, {kAspect16x9, "16:9"}, {kAspect21x9, "21:9"},
               {kAspect32x9, "32:9"}},
              "The wider shapes show more to the sides; the HUD and menus stay 4:3 in the middle. A shape that differs "
              "from your screen's is shown with black bars."))
        s.aspect = aspect;
    if (kGame.screen_2d && (aspect == kAspect21x9 || aspect == kAspect32x9))
        Cycle("HUD Width", s.hud_width, {{kHudEdges, "Screen Edges"}, {kHud16x9, "16:9"}},
              "Where the HUD's side pieces sit on an ultrawide picture: out at its edges, or within a 16:9 area in the "
              "middle, nearer your view.");
    if (kGame.team_panel && aspect != kAspect4x3)
        Cycle("Team Panel", s.team_panel, {{kTeamCentred, "Centred"}, {kTeamJoined, "Joined"}},
              "Where the team panel sits on a wide picture: in the middle, or joined to your own panel at the left as "
              "on the original 4:3 screen.");

    if (kGame.fov > 0) {
        std::vector<Choice> angles;
        std::snprintf(text, sizeof(text), "%.0f (Default)", kGame.fov);
        angles.push_back({0, text});
        for (uint32_t a = 60; a <= 120; a += 5)
            if (a != uint32_t(kGame.fov + 0.5f)) angles.push_back({a, std::to_string(a)});
        std::sort(angles.begin(), angles.end(), [](const Choice& a, const Choice& b) {
            return (a.value ? a.value : uint32_t(kGame.fov + 0.5f)) < (b.value ? b.value : uint32_t(kGame.fov + 0.5f));
        });
        Cycle("Field of View", s.fov, angles,
              "Horizontal degrees as on a 4:3 screen; a wider aspect ratio adds to the sides. Aiming zooms in from it as "
              "usual.");
    }

    Toggle("Vertical Sync", s.vsync, "Waits for the monitor's refresh: no tearing, a little more latency.");
    Toggle("HDR Output", s.hdr_output,
           HdrDisplay() ? "HDR10: highlights such as the sun, fire and flashes reach your display's peak brightness; the "
                          "rest stays at Windows' SDR content brightness."
                        : "Needs Windows HDR turned on for this display (Settings > System > Display). Off there, the "
                          "game shows in SDR either way.");
    std::vector<Choice> caps = {{kFpsCapRefresh, "Refresh Rate"}};
    for (uint32_t f : {30u, 60u, 75u, 90u, 120u, 144u, 165u, 240u})
        if (!kGame.max_fps || f <= kGame.max_fps) caps.push_back({f, std::to_string(f)});
    if (!kGame.max_fps) caps.push_back({0, "Unlimited"});
    Cycle("Max Frame Rate", s.fps_cap, caps,
          kGame.max_fps ? "This game's timing (recoil and more) only holds up to 60 FPS for now." : "");
    Toggle("FPS Counter", s.fps_counter, "Frames a second, top left.");
    if (kGame.screen_2d)
        Toggle("Hide HUD", s.hide_hud,
               "Hides everything drawn flat over the 3D view in play, subtitles and the pause menu included. Menu "
               "screens still show.");
    GameValuesIn("Display");

    Section("Graphics");
    if (kGame.grass_distance) {
        std::vector<Choice> distances;
        // stored as a percent, shown as the distance's multiple: 1x, 1.5x ... 4x
        for (uint32_t p = 100; p <= 400; p += 50) {
            char label[24];
            std::snprintf(label, sizeof(label), p == 100 ? "%gx (Default)" : "%gx", p / 100.0);
            distances.push_back({p, label});
        }
        Cycle("Grass Distance", s.grass_distance, distances,
              "How far grass reaches before it fades out, against the game's own. More costs a few frames on grassy maps.");
    }
    Cycle("Anisotropic Filtering", s.aniso, {{0, "Default"}, {2, "2x"}, {4, "4x"}, {8, "8x"}, {16, "16x"}},
          "Sharper textures on surfaces seen at an angle, like the ground ahead.");
    Cycle("MSAA", s.msaa, {{0, "Off"}, {2, "2x"}, {4, "4x"}, {8, "8x"}},
          "Smooths the edges of 3D shapes while keeping the image sharp. Not alpha tested edges (fences, foliage); "
          "SMAA does those, and the two combine.");
    Toggle("SMAA", s.smaa,
           "Smooths jagged edges over the whole picture, HUD included, fences and foliage too. Slightly softer image.");
    if (kGame.ambient_occlusion) {
        Cycle("Ambient Occlusion", s.ambient_occlusion, {{0, "Off"}, {1, "SSAO"}, {2, "GTAO"}},
              "Darkens creases, corners and where things meet the ground. GTAO is the more accurate and a little "
              "slower.");
        std::vector<Choice> strengths;
        for (uint32_t p : {25u, 50u, 75u, 100u, 125u, 150u, 200u}) strengths.push_back({p, std::to_string(p) + "%"});
        Cycle("AO Strength", s.ao_strength, strengths, "How dark ambient occlusion makes things.");
    }
    GameValuesIn("Graphics");

    Section("Audio");
    Cycle("Output", s.audio_output, {{audio::kOutputAuto, "Automatic"},
                                     {audio::kOutputStereo, "Stereo"},
                                     {audio::kOutputSurround, "5.1 Surround"},
                                     {audio::kOutputMono, "Mono"}},
          "Automatic follows the speakers Windows has set up.");
    GameValuesIn("Audio");

    Section("General");
    Toggle("Pause On Focus Loss", s.pause_on_focus_loss,
           "The game and its sound wait while the window is in the background or minimized.");
    if (kGame.skip_intros)
        Toggle("Skip Intros", s.skip_intros, "The logo and rating movies at start up. Takes effect the next start.");
    if (kGame.persistent_bodies)
        Cycle("Persistent Bodies", s.persistent_bodies,
              {{0, "Off (Original)"}, {32, "32"}, {64, "64"}, {128, "128"}, {kBodiesAll, "All"}},
              kGame.persistent_bodies_hint ? kGame.persistent_bodies_hint
                                           : "How many dead soldiers stay on the map, newest first. Off removes each body "
                                             "when the next soldier dies, as the original does.");
    if (kGame.weapon_tuning)
        Cycle("Recoil System", s.weapon_tuning, {{0, "Original"}, {1, "Revised"}},
              "Revised puts the values in weapon_tuning.ini beside the exe (recoil, sway, accuracy, fire rate per weapon) "
              "over the game's. Takes effect the next start.");

    // the game's own sliders, each under its section (a section heading when it changes)
    GameValuesIn("General");
    const char* section = nullptr;
    for (size_t i = 0; i < kGame.values.size() && i < s.values.size(); i++) {
        const GameValue& v = kGame.values[i];
        if (OwnSection(v.section)) continue;  // listed in its section above
        if (!section || std::strcmp(section, v.section) != 0) Section(section = v.section);
        ImGui::PushID(int(1000 + i));
        ValueSlider(v, s.values[i]);
        ImGui::PopID();
    }

    // only with developer_mode = true in settings.toml: aids for testing, never shown to players
    if (s.developer_mode) {
        Section("Developer");
        Toggle("God Mode", s.god_mode, "The player takes no lasting damage. For this session only.");
    }
}

// the game's aiming help (GameInfo::aim_assist), in both the Mouse and Keyboard and the Controller tabs
constexpr const char* kAimAssistHint =
    "The game's own Auto Sighting option (also in its Game Options). On, sighted near an enemy your aim is pulled "
    "onto them and jumps to the next one nearby. Off, your aim goes only where you move it.";
constexpr const char* kTargetZoomHint =
    "Sighted on an enemy, the game zooms in by how far away they are, so each target has its own zoom. Off, the "
    "zoom stays as your sights or scope have it. Works with Auto-Sighting on or off.";
constexpr const char* kAcquisitionHint =
    "The game's own Acquisition Icon option (also in its Game Options): the red dot over the enemy you are sighted "
    "on. With Target Zoom off it sits away from the enemy, so you may want it off too.";
constexpr const char* kZoomSensitivityHint =
    "With Target Zoom: as the game zooms in on a target, your aim slows down to match, for finer aim on far "
    "targets. Off, your aim keeps the same speed however far it zooms. The original game has this on at 100%.";
constexpr const char* kZoomStrengthHint =
    "How much the target zoom slows your aim. 100%: the picture moves as fast on screen as before the zoom. Lower: "
    "less slowdown.";

// Target Zoom, and under it Zoom Sensitivity with its strength
void DrawTargetZoom(Settings& s) {
    Toggle("Target Zoom", s.auto_zoom, kTargetZoomHint);
    if (s.auto_zoom) {
        Toggle("Zoom Sensitivity", s.zoom_sensitivity, kZoomSensitivityHint);
        if (s.zoom_sensitivity) {
            std::vector<Choice> shares;
            for (uint32_t p = 10; p <= 100; p += 10) shares.push_back({p, std::to_string(p) + "%"});
            Cycle("Strength", s.zoom_sensitivity_percent, shares, kZoomStrengthHint);
        }
    }
    Toggle("Acquisition Icon", s.acquisition_icon, kAcquisitionHint);
}

void DrawMouseKeyboard() {
    Settings& s = g_draft;
    Section("Mouse");
    Slider("Horizontal Sensitivity", s.mouse_x, 0.1f, 10.0f, 0.1f, "How far the view turns for the mouse's movement.");
    Slider("Vertical Sensitivity", s.mouse_y, 0.1f, 10.0f, 0.1f, "How far the view tilts for the mouse's movement.");
    Toggle("Invert X Axis", s.invert_mouse_x, "Mouse right turns left.");
    Toggle("Invert Y Axis", s.invert_mouse_y, "Mouse forward looks down.");
    if (kGame.aim_assist) {
        Toggle(kGame.aim_assist_name ? kGame.aim_assist_name : "Auto-Sighting", s.aim_assist,
               kGame.aim_assist_hint ? kGame.aim_assist_hint : kAimAssistHint);
        if (kGame.aim_assist_zoom) DrawTargetZoom(s);
    }
    Section("Movement");
    const std::vector<Choice> modes = {{0, "Hold"}, {1, "Toggle"}};
    Cycle("Slow Walk", s.slow_walk_mode, modes, "Hold: slow while the key is held. Toggle: a press slows, another goes back.");
    if (kGame.movement_modes) {
        std::string hint = std::string("Hold: ") + kGame.sprint_name + " while the key is held. Toggle: a press starts, another stops.";
        Cycle(kGame.sprint_name, s.sprint_mode, modes, hint.c_str());
    }
    if (kGame.walk_speeds)
        Cycle("Walking Speed", s.walk_speed_mode, {{0, "Simple"}, {1, "Advanced"}},
              kGame.walk_speeds_hint ? kGame.walk_speeds_hint
                                     : "Simple: the movement keys walk at one speed. Advanced: the scroll wheel steps the "
                                       "walking speed up and down.");
    if (kGame.lean_modes) {
        Cycle("Lean", s.lean_mode, modes,
              kGame.lean_hint ? kGame.lean_hint
                              : "Hold: lean while the key is held. Toggle: a press leans, the same key again stands up. "
                                "Moving while leaning is always at a slow walk, so it does not end the lean.");
        if (kGame.aim_modes)
            Cycle("Aim", s.aim_mode, modes, "Hold: aim while the key is held. Toggle: a press aims, another lowers.");
    }
    Section("Keyboard");
    for (int i = 0; i < int(kGame.key_actions.size()); i++) KeyRow(i);
}

// INPUT DEVICES (GameInfo::input_devices): what each console port has plugged in, for split screen. A step goes to the
// next choice whose devices no other player has and whose controller is plugged in; player 1 never has none, so
// something always drives the game (Nightfire's port does the same)
constexpr PlayerDevices kDeviceChoices[] = {{true, -1}, {false, 0}, {false, 1}, {false, 2}, {false, 3}, {true, 0},
                                            {true, 1},  {true, 2},  {true, 3},  {false, -1}};

std::string DevicesText(const PlayerDevices& p) {
    std::string text = p.keyboard && p.pad >= 0 ? "Keyboard + Controller " + std::to_string(p.pad + 1)
                       : p.keyboard           ? "Keyboard"
                       : p.pad >= 0           ? "Controller " + std::to_string(p.pad + 1)
                                              : "Not Connected";
    if (p.pad >= 0 && !input::SlotPlugged(p.pad)) text += " (Unplugged)";
    return text;
}

bool DevicesFree(const Settings& s, int player, const PlayerDevices& choice) {
    if (player == 0 && !choice.keyboard && choice.pad < 0) return false;
    if (choice.pad >= 0 && !input::SlotPlugged(choice.pad)) return false;
    for (int other = 0; other < kGame.input_players; other++) {
        const PlayerDevices& o = s.players[size_t(other)];
        if (other != player && ((choice.keyboard && o.keyboard) || (choice.pad >= 0 && choice.pad == o.pad))) return false;
    }
    return true;
}

void DrawInputDevices(Settings& s) {
    Section("Input Devices");
    // the hint: which controller is in which slot
    static std::string hint;
    hint = "Which devices each player uses, for split screen. ";
    bool any = false;
    for (int slot = 0; slot < 4; slot++) {
        std::string name = input::SlotName(slot);
        if (name.empty()) continue;
        hint += (any ? "; Controller " : "Controller ") + std::to_string(slot + 1) + ": " + name;
        any = true;
    }
    hint += any ? "." : "No controller is plugged in.";
    constexpr int count = int(std::size(kDeviceChoices));
    for (int player = 0; player < kGame.input_players; player++) {
        PlayerDevices& port = s.players[size_t(player)];
        std::string label = "Player " + std::to_string(player + 1);
        int step = Stepper(label.c_str(), DevicesText(port), hint.c_str());
        if (!step) continue;
        int at = 0;
        for (int i = 0; i < count; i++)
            if (kDeviceChoices[i] == port) at = i;
        for (int tries = 1; tries < count; tries++) {
            at = (at + step + count) % count;
            if (DevicesFree(s, player, kDeviceChoices[at])) {
                port = kDeviceChoices[at];
                break;
            }
        }
    }
}

void DrawController() {
    Settings& s = g_draft;
    Section("Controller");
    Toggle("Vibration", s.vibration, "Rumble on controllers that have it.");
    Toggle("Invert X Axis", s.pad_invert_x, "The look stick: right turns left.");
    Toggle("Invert Y Axis", s.pad_invert_y, "The look stick: up looks down.");
    if (kGame.aim_assist) {  // the same settings as in Mouse and Keyboard
        Toggle(kGame.aim_assist_name ? kGame.aim_assist_name : "Auto-Sighting", s.aim_assist,
               kGame.aim_assist_hint ? kGame.aim_assist_hint : kAimAssistHint);
        if (kGame.aim_assist_zoom) DrawTargetZoom(s);
    }
    if (kGame.input_devices) DrawInputDevices(s);
}

// the tab's settings back to their defaults, in the copy
char g_password[128 * 4 + 1]{};
void ResetTab() {
    if (g_tab == 3) {
        g_draft.live_upnp = Defaults().live_upnp;
        g_draft.live_offline = false;
        g_draft.live_account = Defaults().live_account;
        SecureZeroMemory(g_password, sizeof g_password);
        return;
    }
    Settings& s = g_draft;
    const Settings& d = Defaults();
    if (g_tab == 0) {
        s.display_mode = d.display_mode;
        s.width = d.width;
        s.height = d.height;
        s.render_percent = d.render_percent;
        s.aspect = d.aspect;
        s.hud_width = d.hud_width;
        s.team_panel = d.team_panel;
        s.fov = d.fov;
        s.fps_cap = d.fps_cap;
        s.vsync = d.vsync;
        s.hdr_output = d.hdr_output;
        s.fps_counter = d.fps_counter;
        s.hide_hud = d.hide_hud;
        s.skip_intros = d.skip_intros;
        s.pause_on_focus_loss = d.pause_on_focus_loss;
        s.aniso = d.aniso;
        s.smaa = d.smaa;
        s.msaa = d.msaa;
        s.ambient_occlusion = d.ambient_occlusion;
        s.ao_strength = d.ao_strength;
        s.grass_distance = d.grass_distance;
        s.persistent_bodies = d.persistent_bodies;
        s.weapon_tuning = d.weapon_tuning;
        s.audio_output = d.audio_output;
        s.values = d.values;
    } else if (g_tab == 1) {
        s.mouse_x = d.mouse_x;
        s.mouse_y = d.mouse_y;
        s.invert_mouse_x = d.invert_mouse_x;
        s.invert_mouse_y = d.invert_mouse_y;
        s.aim_assist = d.aim_assist;
        s.acquisition_icon = d.acquisition_icon;
        s.auto_zoom = d.auto_zoom;
        s.zoom_sensitivity = d.zoom_sensitivity;
        s.zoom_sensitivity_percent = d.zoom_sensitivity_percent;
        s.slow_walk_mode = d.slow_walk_mode;
        s.sprint_mode = d.sprint_mode;
        s.lean_mode = d.lean_mode;
        s.aim_mode = d.aim_mode;
        s.walk_speed_mode = d.walk_speed_mode;
        s.keys = d.keys;
    } else {
        s.vibration = d.vibration;
        s.pad_invert_x = d.pad_invert_x;
        s.pad_invert_y = d.pad_invert_y;
        s.players = d.players;
    }
}

void Apply() {
    Settings& s = Get();
    bool display = s.display_mode != g_draft.display_mode || s.width != g_draft.width || s.height != g_draft.height;
    s = g_draft;
    live::SetOffline(s.live_offline);
    bool changed = live::Current().config != s.live_account;
    live::Configure(s.live_account);
    if (changed) live::AutoSignIn();
    audio::SetOutputMode(s.audio_output);
    ApplyKeys();
    Save();
    if (display) ApplyDisplay();
}

enum class CommunityPage { Account, Friends, Inbox, Squad, Players, Stats };
struct CommunityPanel {
    uint64_t generation = 0;
    CommunityPage page = CommunityPage::Account;
    std::future<live::MatchReply> pending;
    bool mutation = false;
    bool loadFailed = false;
    double refresh = 0;
    std::string content, notice;
    char tag[16]{}, message[161]{}, squad[25]{};

    void Load() {
        static const wchar_t* paths[] = {L"", L"friends", L"inbox", L"squad", L"players", L"stats"};
        mutation = false;
        pending = live::CommunityRequest(paths[int(page)], {});
    }

    void Select(CommunityPage next) {
        page = next;
        loadFailed = false;
        content.clear();
        notice.clear();
        SecureZeroMemory(g_password, sizeof g_password);
        if (page != CommunityPage::Account) Load();
    }

    void Action(const char* label, const wchar_t* path, std::string body) {
        if (!ImGui::Button(label)) return;
        mutation = true;
        notice.clear();
        pending = live::CommunityRequest(path, std::move(body));
    }

    bool Draw(const live::State& state) {
        bool online = state.phase == live::Phase::SignedIn && !state.config.guest;
        if (!online || generation != state.generation) {
            *this = {};
            generation = state.generation;
        }
        if (pending.valid() && pending.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            auto reply = pending.get();
            refresh = ImGui::GetTime() + 15;
            if (reply.status != 200) {
                notice = reply.data.empty() ? "Community service unavailable." : reply.data;
                if (!mutation) {
                    content.clear();
                    loadFailed = true;
                }
            } else if (mutation) {
                notice = reply.data;
                if (page == CommunityPage::Inbox) message[0] = 0;
                Load();
            } else {
                if (loadFailed) notice.clear();
                loadFailed = false;
                content = std::move(reply.data);
            }
        }
        static const char* labels[] = {"Account", "Friends", "Inbox", "Squad", "Players", "Stats"};
        for (int i = 0; i < 6; ++i) {
            if (i) ImGui::SameLine(0, 8);
            ImGui::BeginDisabled(i == int(page) || !online || (pending.valid() && mutation));
            if (ImGui::Button(labels[i])) Select(CommunityPage(i));
            ImGui::EndDisabled();
        }
        ImGui::Separator();
        if (page == CommunityPage::Account) return false;
        if (!pending.valid() && !ImGui::GetIO().WantTextInput && ImGui::GetTime() >= refresh) Load();
        ImGui::Text("%s  /  %s", state.config.gamertag.c_str(), labels[int(page)]);
        ImGui::SameLine(0, 12);
        ImGui::BeginDisabled(pending.valid());
        if (ImGui::Button("Refresh")) {
            notice.clear();
            Load();
        }
        if (page == CommunityPage::Friends || page == CommunityPage::Inbox || page == CommunityPage::Squad) {
            ImGui::InputTextWithHint("##recipient", "Gamertag", tag, sizeof tag);
            if (page == CommunityPage::Friends) {
                Action("Request", L"request", tag);
                ImGui::SameLine(0, 8);
                Action("Accept", L"accept", tag);
                ImGui::SameLine(0, 8);
                Action("Remove / decline", L"remove", tag);
            } else if (page == CommunityPage::Inbox) {
                ImGui::InputTextWithHint("##message", "Message to a friend (160 ASCII characters)", message, sizeof message);
                Action("Send", L"message", std::string(tag) + "\n" + message);
            } else {
                Action("Invite friend", L"invite", tag);
                ImGui::InputTextWithHint("##squad", "Squad name", squad, sizeof squad);
                Action("Create", L"create", squad);
                ImGui::SameLine(0, 8);
                Action("Join invited squad", L"join", squad);
                ImGui::SameLine(0, 8);
                if (ImGui::Button("Leave...")) ImGui::OpenPopup("Leave squad");
                if (ImGui::BeginPopup("Leave squad")) {
                    ImGui::TextUnformatted("Command passes to another member.\nAn empty squad is deleted.");
                    Action("Confirm leave", L"leave", {});
                    if (mutation && pending.valid()) ImGui::CloseCurrentPopup();
                    ImGui::EndPopup();
                }
            }
        } else if (page == CommunityPage::Players) {
            ImGui::TextWrapped("Recent players from shared Live sessions.");
        } else {
            ImGui::TextWrapped("This game's Xbox Live sessions, including games hosted. Each lobby counts once per player.");
        }
        ImGui::EndDisabled();
        if (!notice.empty()) ImGui::TextWrapped("%s", notice.c_str());
        ImGui::Separator();
        ImGui::TextWrapped("%s", content.empty() && pending.valid() ? "Loading..." : content.c_str());
        return true;
    }
};
CommunityPanel g_panel;

void DrawLive() {
    auto state = live::Current();
    if (g_panel.Draw(state)) return;
    ImGui::BeginDisabled(!g_draft.live_direct);
    Toggle("UPnP when hosting", g_draft.live_upnp, "Request temporary UDP 1000 and 1010 mappings. Renew every 45 seconds while hosting. Requires direct UDP.");
    ImGui::EndDisabled();
    Toggle("Appear offline", g_draft.live_offline, "Apply to hide your presence from friends. Public games stay listed.");
    if (state.profile_offline) ImGui::TextWrapped("Appear Offline is enabled in the game profile.");
    auto& c = g_draft.live_account;
    Toggle("Enable community Xbox Live", c.enabled, "Sign in automatically at launch using the configured server.");
    ImGui::TextWrapped(g_draft.live_direct ? "Both games share this account. Direct play shares your IP with other players."
                                         : "Both games share this account. Relay-only mode is set in settings.toml.");
    ImGui::TextWrapped("Restart the game after first enabling Live to refresh menu labels.");
    char server[193], tag[16];
    std::snprintf(server, sizeof server, "%s", c.server.c_str());
    std::snprintf(tag, sizeof tag, "%s", c.gamertag.c_str());
    ImGui::TextUnformatted("Account server (HTTPS or local test server)");
    if (ImGui::InputText("##server", server, sizeof server)) {
        c.server = server;
        SecureZeroMemory(g_password, sizeof g_password);
    }
    ImGui::TextWrapped("Gamertag (3-15 letters, numbers or underscores, start with a letter)");
    if (ImGui::InputText("##tag", tag, sizeof tag)) c.gamertag = tag;
    Toggle("Play as guest", c.guest, "Host or join without a password. Use a name that isn't already taken.");
    if (c.guest) {
        SecureZeroMemory(g_password, sizeof g_password);
        ImGui::TextWrapped("Guest progress is temporary. Create an account to save stats, friends and squad membership.");
    } else {
        ImGui::TextWrapped("Community password (10-128 characters). Never use your Microsoft password.");
        ImGui::InputText("##password", g_password, sizeof g_password,
                         ImGuiInputTextFlags_Password | ImGuiInputTextFlags_NoUndoRedo);
        ImGui::TextWrapped("Windows Credential Manager saves your password. Leave blank to reuse it.");
    }
    bool same = state.config == c;
    ImGui::BeginDisabled(same && (state.phase == live::Phase::Pending || state.phase == live::Phase::SignedIn));
    bool create = !c.guest && ImGui::Button("Create account");
    if (!c.guest) ImGui::SameLine(0, 12);
    bool login = ImGui::Button(c.guest ? "Sign in as guest" : "Sign in");
    ImGui::EndDisabled();
    if (create || login) {
        c.enabled = true;
        if (live::Valid(c)) {
            Get().live_account = c;
            Get().live_direct = g_draft.live_direct;
            Get().live_upnp = g_draft.live_upnp;
            Get().live_offline = g_draft.live_offline;
            live::SetOffline(Get().live_offline);
            Save();
            live::Configure(c);
            live::SignIn(create, g_password);
        }
        SecureZeroMemory(g_password, sizeof g_password);
    }
    ImGui::BeginDisabled(!same);
    if (ImGui::Button("Sign out")) {
        live::SignOut();
        SecureZeroMemory(g_password, sizeof g_password);
    }
    if (!c.guest) ImGui::SameLine(0, 12);
    if (!c.guest && ImGui::Button("Forget password")) {
        live::SignOut(true);
        SecureZeroMemory(g_password, sizeof g_password);
    }
    ImGui::EndDisabled();
    if (!live::Valid(c)) ImGui::TextWrapped("Enter a valid server and gamertag.");
    else if (same) ImGui::TextWrapped("%s", state.status.c_str());
}

void Close() {
    g_panel = {};
    SecureZeroMemory(g_password, sizeof g_password);
    input::CancelKeyCapture();
    g_bind_row = -1;
    g_open = false;
    g_quit_armed = false;  // Quit Game asks again next time
}

// a footer or tab button; true when clicked
bool PanelButton(const char* label, ImVec2 at, ImVec2 size, ImU32 fill, ImU32 hover, ImU32 text) {
    ImGui::SetCursorScreenPos(at);
    bool clicked = ImGui::InvisibleButton(label, size);
    bool on = ImGui::IsItemHovered() || ImGui::IsItemFocused();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(at, {at.x + size.x, at.y + size.y}, on ? hover : fill);
    std::string shown = label;  // an id after ## is not shown, as ImGui's own labels
    shown = shown.substr(0, shown.find("##"));
    CenteredText(dl, at, {at.x + size.x, at.y + size.y}, text, shown);
    return clicked;
}

void DrawFps(double fps) {
    char text[32];
    std::snprintf(text, sizeof(text), "FPS: %.1f", fps);
    ImGuiIO& io = ImGui::GetIO();
    ImFont* font = io.Fonts->Fonts.Size > 1 ? io.Fonts->Fonts[1] : nullptr;
    float size = Em() * 1.45f;
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    ImVec2 at{size * 0.6f, size * 0.45f};
    dl->AddText(font, size, {at.x + 2, at.y + 2}, IM_COL32(0, 0, 0, 220), text);
    dl->AddText(font, size, at, IM_COL32(255, 255, 255, 240), text);
}

void Style() {
    Theme();
    float em = Em();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 0;
    style.ChildRounding = 0;
    style.FrameRounding = 0;
    style.WindowBorderSize = 0;
    style.ChildBorderSize = 0;
    style.WindowPadding = {0, 0};
    style.ItemSpacing = {0, std::round(em * 0.12f)};
    style.ScrollbarSize = std::round(em * 0.4f);
    style.ScrollbarRounding = 0;
    ImVec4* c = style.Colors;
    c[ImGuiCol_Text] = ImGui::ColorConvertU32ToFloat4(kText);
    c[ImGuiCol_WindowBg] = {0, 0, 0, 0};
    c[ImGuiCol_ChildBg] = {0, 0, 0, 0};
    c[ImGuiCol_Header] = {0, 0, 0, 0};
    c[ImGuiCol_HeaderHovered] = ImGui::ColorConvertU32ToFloat4(kRowOn);
    c[ImGuiCol_HeaderActive] = ImGui::ColorConvertU32ToFloat4(kRowOn);
    c[ImGuiCol_NavHighlight] = ImGui::ColorConvertU32ToFloat4(kBorder);
    c[ImGuiCol_ScrollbarBg] = {0, 0, 0, 0};
    c[ImGuiCol_ScrollbarGrab] = {0.75f, 0.75f, 0.72f, 0.75f};
    c[ImGuiCol_ScrollbarGrabHovered] = {0.85f, 0.85f, 0.82f, 0.9f};
    c[ImGuiCol_ScrollbarGrabActive] = {0.95f, 0.95f, 0.92f, 1.0f};
}

}  // namespace

bool MenuOpen() { return g_open.load(); }

void ToggleMenu() {
    std::lock_guard lock(UiLock());
    if (g_open.load()) {
        Close();
        return;
    }
    g_modes = Resolutions();
    g_draft = Get();
    g_open = true;
}

void DrawMenu(double fps) {
    ImGuiIO& io = ImGui::GetIO();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    // the font was made for the monitor's height: a smaller window shrinks it
    float want = kMenuFontPx * std::max(vp->Size.y, 480.0f) / 720.0f;
    float made = io.Fonts->Fonts.empty() ? kMenuFontPx : io.Fonts->Fonts[0]->FontSize;
    io.FontGlobalScale = std::min(1.0f, want / made);
    bool open = g_open.load();
    io.MouseDrawCursor = open;
    if (Get().fps_counter) DrawFps(fps);
    if (!open) return;
    Style();
    FinishBinding();
    if (g_bind_row < 0 && !io.WantTextInput && !ImGui::IsAnyItemActive()) {  // tabs: Ctrl+Tab, Q and E, a controller's shoulders
        int dir = 0;
        if (ImGui::IsKeyPressed(ImGuiKey_Q) || ImGui::IsKeyPressed(ImGuiKey_GamepadL1)) dir = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_E) || ImGui::IsKeyPressed(ImGuiKey_GamepadR1)) dir = 1;
        if (ImGui::IsKeyPressed(ImGuiKey_Tab) && io.KeyCtrl) dir = io.KeyShift ? -1 : 1;
        if (dir) g_tab = (g_tab + 4 + dir) % 4;
    }

    float em = Em();
    float vw = vp->Size.x, vh = vp->Size.y;
    ImVec2 size{std::round(std::min(vh * 0.9f, vw * 0.94f)), std::round(vh * (g_tab == 3 ? 0.78f : 0.58f))};
    ImVec2 pos{std::round(vp->Pos.x + (vw - size.x) * 0.5f), std::round(vp->Pos.y + (vh - size.y) * 0.5f)};
    ImGui::SetNextWindowPos(pos);
    ImGui::SetNextWindowSize(size);
    constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollWithMouse;
    ImGui::Begin("##settings", nullptr, kFlags);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(pos, {pos.x + size.x, pos.y + size.y}, kPanel);
    dl->AddRect(pos, {pos.x + size.x, pos.y + size.y}, kBorder, 0, 0, std::max(1.0f, std::round(em * 0.12f)));

    float pad = std::round(size.x * 0.031f);
    float inner_w = size.x - pad * 2;
    float y = pos.y + em * 1.0f;
    CenteredText(dl, {pos.x, y}, {pos.x + size.x, y + em * 1.4f}, kText, "SETTINGS");
    y += em * 1.4f;

    // tabs
    const char* tabs[] = {"Recomp", "Mouse & Keys", "Controller", "Xbox Live"};
    float tab_h = std::round(em * 1.45f), tab_w = inner_w / 4;
    for (int i = 0; i < 4; i++) {
        ImVec2 at{pos.x + pad + i * tab_w, y};
        ImGui::SetCursorScreenPos(at);
        ImGui::PushID(i);
        if (ImGui::InvisibleButton("##tab", {tab_w, tab_h})) g_tab = i;
        bool hover = ImGui::IsItemHovered() || ImGui::IsItemFocused();
        ImGui::PopID();
        dl->AddRectFilled(at, {at.x + tab_w, at.y + tab_h}, g_tab == i ? kTabOn : hover ? kTabHover : kTabOff);
        Text(dl, {at.x + em * 0.2f, at.y + (tab_h - em) * 0.5f}, kText, Upper(tabs[i]));
    }
    y += tab_h + em * 0.25f;

    // the list
    float foot_h = std::round(em * 1.45f);
    float list_h = pos.y + size.y - y - foot_h - em * 2.6f;
    ImGui::SetCursorScreenPos({pos.x + pad, y});
    ImGui::BeginChild("##list", {inner_w, list_h}, ImGuiChildFlags_None, ImGuiWindowFlags_NoSavedSettings);
    ImGui::PushItemWidth(-1);
    if (g_tab == 0) DrawRecomp();
    else if (g_tab == 1) DrawMouseKeyboard();
    else if (g_tab == 2) DrawController();
    else DrawLive();
    ImGui::Dummy({0, em * 0.4f});
    ImGui::PopItemWidth();
    ImGui::EndChild();
    float list_bottom = y + list_h;
    dl->AddLine({pos.x + pad, list_bottom}, {pos.x + pad + inner_w, list_bottom}, kLine, 1.0f);

    // footer: Quit Game, Bug Report, Back, Defaults, Apply; the two on the left tell what they do in a tooltip
    float fy = pos.y + size.y - foot_h - em * 1.3f;
    // each button wide enough for its longest label with a margin
    float bw = std::round(std::max(inner_w * 0.12f, ImGui::CalcTextSize("Confirm Quit").x + em * 1.6f));
    float gap = std::round(em * 0.35f);
    float bx = pos.x + pad + inner_w - bw * 3 - gap * 2;
    float rx = bx - bw - gap * 3;  // Bug Report, set apart from the settings' buttons
    float qx = rx - bw - gap;      // Quit Game, beside it
    if (ImGui::IsMouseHoveringRect({qx, fy}, {qx + bw, fy + foot_h}))
        Tip(g_quit_armed ? "Click again to close the game. Progress since your last save is lost."
                         : "Closes the game, after a second click to confirm. Progress since your last save is lost.");
    if (ImGui::IsMouseHoveringRect({rx, fy}, {rx + bw, fy + foot_h}))
        Tip("Makes a zip on your Desktop with the game's logs, settings and newest crash dump (your Windows user name "
            "taken out of the logs) and opens the project's issue page: attach it there and say what happened.");
    bool changed = !(g_draft == Get());
    bool close = false;
    // the logs, settings and newest crash dump into a zip on the Desktop for a GitHub issue (core/report.cpp); off the
    // UI thread: zipping takes a moment
    if (PanelButton("Bug Report", {rx, fy}, {bw, foot_h}, kButton, kButtonOn, kText)) {
        close = true;
        std::thread([] { report::Create(); }).detach();
    }
    // Quit Game: a first click arms it (red, Confirm Quit), a second closes the window as its close button does
    if (PanelButton(g_quit_armed ? "Confirm Quit##quit" : "Quit Game##quit", {qx, fy}, {bw, foot_h},
                    g_quit_armed ? IM_COL32(150, 48, 40, 255) : kButton, g_quit_armed ? IM_COL32(180, 60, 48, 255) : kButtonOn,
                    kText)) {
        if (g_quit_armed) {
            LOGR("Quit Game (the F10 overlay)");
            close = true;
            PostMessageW(static_cast<HWND>(Window()), WM_CLOSE, 0, 0);
        }
        g_quit_armed = !g_quit_armed;
    }
    if (PanelButton("Back", {bx, fy}, {bw, foot_h}, kButton, kButtonOn, kText)) close = true;
    if (PanelButton("Defaults", {bx + bw + gap, fy}, {bw, foot_h}, kButton, kButtonOn, kText)) ResetTab();
    if (PanelButton("Apply", {bx + (bw + gap) * 2, fy}, {bw, foot_h}, kButton, kButtonOn, changed ? kText : kDim) &&
        changed)
        Apply();
    ImGui::End();
    if (close) Close();
}

}  // namespace app
