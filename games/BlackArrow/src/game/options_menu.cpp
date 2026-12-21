// Recomp Settings is a separate entry below Xbox Live in the original Options menu.
//
// Black Arrow (2026-12-18): Rainbow Six 3's file at Black Arrow's addresses. The notes below give Rainbow Six 3's;
// here: set-up 0x3AD5B0, pages 0x3AB010, title 0x3AAFD0 (eax the object, edi the text), switcher 0x3AD0C0 (Live case 6
// at +0x4C), page lookup 0x18BDC0, button 0x18BF20, listener add 0x7E3B0, page handler 0x377070 (made by 0x1AB670),
// row 0x1AB7E0 (vtables 0x54C5A4 / 0x54C588: press 0x1AB9F0, accept 0x1AC2B0), popup [0x5A7E48], place 0x29C160 (edi
// the popup), show 0x29E5E0, texts 0x3B8510 (edi the element; area, text), recording readers 0x16F20 / 0x19870.
// The buttons are 0x6C bigger: state +0xD0, press list +0xD4. No page-prepare call in the set-up.
//
// How the game's options work (measured 2026-12-18):
// - The options object (0x336D70 sets it up, arg the object) keeps its pages: +0 P_Options, +4 P_OptionsSubPage,
//   +8 Input, +0xC Controller, +0x10 Video, +0x14 Sound, +0x18 Live, its menu set at +0x44 (0x15BD00: esi the set,
//   ebx a name, the page), the open sub-page's number at +0x4C (6 Live). A button press opens a sub-page: the title
//   (0x335B30: eax the object, edi wide text) on P_OptionsSubPage, then 0x223790 / 0x223690 (page, 0) push the page on
//   the draw and input stacks; going back pops the top page when it is the one stored for that sub-page (+0x18).
// - A row is a button (0x15BE60: esi the page, ebx its name) with a listener object in the button's press list at +0x68 (0x9AFF0: esi the
//   list, edx a pointer to the object). The game's rows' objects: +0 a popup listener (vtable 0x48A960: [0] accepted
//   (index, text) ret 8, [1] cancelled, [2] moved), +4 a button listener (vtable 0x48A944: [3] 0x300490 pressed
//   (button) ret 4, opens the popup). Texts: 0x343AB0(area [button+0x28], element name, wide text), stdcall.
// - The popup: one object [0x4DF7F0]; 0x222510 (ecx popup, esi a 4 byte place) centres it; 0x224490 (esi popup;
//   place, list {items of 0x10 bytes: wide text, length + 1, the same, 0; count}, selected, listener) ret 0x10 shows it.
//   0x223B30 accepts: pops the popup, then calls the listener's [0] (index, text).
//
// Add the page when reading Options.mgm. Borrow the Live slot only while the native
// switcher pushes or pops our page. The original Live button and listeners stay intact.
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

namespace {

using app::Settings;

constexpr uint32_t kPopupObject = 0x5A7E48;
constexpr uint32_t kFindPage = 0x18BDC0, kFindButton = 0x18BF20, kAddListener = 0x7E3B0;
// set text: edi the element name; args the area, the text (ret 8). Place: edi the popup, esi the place
constexpr uint32_t kSetText = 0x3B8510, kPlacePopup = 0x29C160, kShowPopup = 0x29E5E0;
constexpr uint32_t kRowPressed = 0x1AB9F0, kRowAccepted = 0x1AC2B0;  // the game's rows' methods, hooked below
constexpr uint32_t kPageHandler = 0x377070;  // edi the page; arg the handler; ret 4
constexpr uint32_t kNothing4 = 0x7D670, kNothing8 = 0x7D7E0, kNothing8b = 0x7D7E0;  // ret 4 / ret 8 / ret 8
constexpr uint32_t kOptionsLive = 0x18, kOptionsSet = 0x44, kOptionsOpen = 0x4C, kOpenLive = 6;


uint8_t* Base() { return mem::Base(); }
bool Readable(uint32_t a, uint32_t n) { return a >= 0x10000 && mem::IsCommitted(a) && mem::IsCommitted(a + n - 1); }
uint32_t R32(uint32_t a) { return *reinterpret_cast<uint32_t*>(Base() + a); }
void W32(uint32_t a, uint32_t v) { *reinterpret_cast<uint32_t*>(Base() + a) = v; }

// --- guest memory for our strings and objects: a bump area, never freed (a few KB a front end)
uint32_t g_area = 0, g_used = 0;
constexpr uint32_t kAreaSize = 256 * 1024;
uint32_t Alloc(uint32_t n) {
    n = (n + 15) & ~15u;
    if (!g_area) g_area = mem::AllocSystem(kAreaSize);
    if (!g_area || g_used + n > kAreaSize) return 0;
    uint32_t a = g_area + g_used;
    g_used += n;
    std::memset(Base() + a, 0, n);
    return a;
}
uint32_t Narrow(const std::string& s) {
    uint32_t a = Alloc(uint32_t(s.size() + 1));
    if (a) std::memcpy(Base() + a, s.c_str(), s.size() + 1);
    return a;
}
uint32_t Wide(const std::string& s, uint32_t into = 0) {
    uint32_t a = into ? into : Alloc(uint32_t(s.size() * 2 + 2));
    if (!a) return 0;
    for (size_t i = 0; i <= s.size(); i++) {
        uint16_t c = i < s.size() ? uint8_t(s[i]) : 0;
        std::memcpy(Base() + a + i * 2, &c, 2);
    }
    return a;
}

// a guest call with register arguments; the caller's registers kept
struct Regs {
    uint32_t eax = 0, ecx = 0, edx = 0, ebx = 0, esi = 0, edi = 0;
};
uint32_t Call(X86Context& ctx, uint32_t fn, const Regs& r, std::initializer_list<uint32_t> args) {
    uint32_t keep[6] = {ctx.eax, ctx.ecx, ctx.edx, ctx.ebx, ctx.esi, ctx.edi};
    ctx.eax = r.eax, ctx.ecx = r.ecx, ctx.edx = r.edx, ctx.ebx = r.ebx, ctx.esi = r.esi, ctx.edi = r.edi;
    uint32_t result = kernel::CallGuest(ctx, fn, args);
    ctx.eax = keep[0], ctx.ecx = keep[1], ctx.edx = keep[2], ctx.ebx = keep[3], ctx.esi = keep[4], ctx.edi = keep[5];
    return result;
}

// --- the settings: each row a label, its choices and the setting's value as one number
struct Choice {
    uint32_t value;
    std::string text;
};
struct Row {
    std::string label;
    std::function<std::vector<Choice>()> choices;
    std::function<uint32_t(const Settings&)> get;
    std::function<void(Settings&, uint32_t)> set;
};
struct Section {
    std::string name;  // shown in the section row
    std::vector<Row> rows;
};

std::vector<Choice> OnOff() { return {{0, "OFF"}, {1, "ON"}}; }
Row Toggle(const char* label, bool Settings::*field) {
    return {label, OnOff, [field](const Settings& s) { return uint32_t(s.*field); },
            [field](Settings& s, uint32_t v) { s.*field = v != 0; }};
}
Row Cycle(const char* label, uint32_t Settings::*field, std::vector<Choice> choices) {
    return {label, [choices] { return choices; }, [field](const Settings& s) { return s.*field; },
            [field](Settings& s, uint32_t v) { s.*field = v; }};
}

// the monitor's modes, each size once, small to large
std::vector<app::Mode> Resolutions() {
    std::vector<app::Mode> out;
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    for (DWORD i = 0; EnumDisplaySettingsW(nullptr, i, &dm); i++) {
        if (dm.dmPelsWidth < 640 || dm.dmPelsHeight < 480) continue;
        app::Mode m{dm.dmPelsWidth, dm.dmPelsHeight};
        if (std::none_of(out.begin(), out.end(),
                         [&](const app::Mode& o) { return o.width == m.width && o.height == m.height; }))
            out.push_back(m);
    }
    std::sort(out.begin(), out.end(), [](const app::Mode& a, const app::Mode& b) {
        return a.width != b.width ? a.width < b.width : a.height < b.height;
    });
    return out;
}

// the most rows a section shows (the page has a row for each below its Section row; Options.mgm has room for no more)
constexpr size_t kMaxRows = 7;

std::vector<Section> BuildSections() {
    const app::GameInfo& g = app::kGame;
    std::vector<Section> out;

    Section display{"DISPLAY", {}};
    display.rows.push_back({"DISPLAY MODE",
                            [] {
                                return std::vector<Choice>{{uint32_t(app::DisplayMode::Fullscreen), "FULLSCREEN"},
                                                           {uint32_t(app::DisplayMode::Borderless), "BORDERLESS"},
                                                           {uint32_t(app::DisplayMode::Windowed), "WINDOWED"}};
                            },
                            [](const Settings& s) { return uint32_t(s.display_mode); },
                            [](Settings& s, uint32_t v) { s.display_mode = app::DisplayMode(v); }});
    // a resolution as its place in the monitor's list, 0 the desktop
    display.rows.push_back(
        {"RESOLUTION",
         [] {
             std::vector<Choice> c;
             app::Mode d = app::Desktop();
             c.push_back({0, "DESKTOP (" + std::to_string(d.width) + "X" + std::to_string(d.height) + ")"});
             auto modes = Resolutions();
             for (size_t i = 0; i < modes.size(); i++)
                 c.push_back({uint32_t(i + 1), std::to_string(modes[i].width) + "X" + std::to_string(modes[i].height)});
             return c;
         },
         [](const Settings& s) {
             auto modes = Resolutions();
             for (size_t i = 0; i < modes.size(); i++)
                 if (s.width == modes[i].width && s.height == modes[i].height) return uint32_t(i + 1);
             return 0u;
         },
         [](Settings& s, uint32_t v) {
             auto modes = Resolutions();
             s.width = v && v <= modes.size() ? modes[v - 1].width : 0;
             s.height = v && v <= modes.size() ? modes[v - 1].height : 0;
         }});
    std::vector<Choice> scales;
    for (uint32_t p : {50u, 75u, 100u, 125u, 150u, 175u, 200u}) scales.push_back({p, std::to_string(p) + "%"});
    display.rows.push_back(Cycle("RENDER RESOLUTION", &Settings::render_percent, scales));
    display.rows.push_back(Cycle("ASPECT RATIO", &Settings::aspect,
                                 {{app::kAspectAuto, "AUTOMATIC"}, {app::kAspect4x3, "4:3 (ORIGINAL)"},
                                  {app::kAspect16x10, "16:10"}, {app::kAspect16x9, "16:9"},
                                  {app::kAspect21x9, "21:9"}, {app::kAspect32x9, "32:9"}}));
    if (g.screen_2d)
        display.rows.push_back(
            Cycle("HUD WIDTH", &Settings::hud_width, {{app::kHudEdges, "SCREEN EDGES"}, {app::kHud16x9, "16:9"}}));
    if (g.team_panel)
        display.rows.push_back(
            Cycle("TEAM PANEL", &Settings::team_panel, {{app::kTeamCentred, "CENTRED"}, {app::kTeamJoined, "JOINED"}}));
    if (g.fov > 0) {
        std::vector<Choice> angles;
        uint32_t own = uint32_t(g.fov + 0.5f);
        for (uint32_t a = 60; a <= 120; a += 5)
            angles.push_back({a == own ? 0 : a, a == own ? std::to_string(a) + " (DEFAULT)" : std::to_string(a)});
        display.rows.push_back(Cycle("FIELD OF VIEW", &Settings::fov, angles));
    }
    out.push_back(display);

    Section picture{"PICTURE", {}};
    picture.rows.push_back(Toggle("VERTICAL SYNC", &Settings::vsync));
    picture.rows.push_back(Toggle("HDR OUTPUT", &Settings::hdr_output));
    std::vector<Choice> caps = {{app::kFpsCapRefresh, "REFRESH RATE"}};
    for (uint32_t f : {30u, 60u, 75u, 90u, 120u, 144u, 165u, 240u})
        if (!g.max_fps || f <= g.max_fps) caps.push_back({f, std::to_string(f)});
    if (!g.max_fps) caps.push_back({0, "UNLIMITED"});
    picture.rows.push_back(Cycle("MAX FRAME RATE", &Settings::fps_cap, caps));
    picture.rows.push_back(Toggle("FPS COUNTER", &Settings::fps_counter));
    if (g.screen_2d) picture.rows.push_back(Toggle("HIDE HUD", &Settings::hide_hud));
    out.push_back(picture);

    Section graphics{"GRAPHICS", {}};
    if (g.grass_distance) {
        std::vector<Choice> d;
        for (uint32_t p = 100; p <= 400; p += 50) {
            char t[24];
            std::snprintf(t, sizeof t, p == 100 ? "%gX (DEFAULT)" : "%gX", p / 100.0);
            d.push_back({p, t});
        }
        graphics.rows.push_back(Cycle("GRASS DISTANCE", &Settings::grass_distance, d));
    }
    graphics.rows.push_back(
        Cycle("ANISOTROPIC FILTERING", &Settings::aniso, {{0, "DEFAULT"}, {2, "2X"}, {4, "4X"}, {8, "8X"}, {16, "16X"}}));
    graphics.rows.push_back(Cycle("MSAA", &Settings::msaa, {{0, "OFF"}, {2, "2X"}, {4, "4X"}, {8, "8X"}}));
    graphics.rows.push_back(Toggle("SMAA", &Settings::smaa));
    if (g.ambient_occlusion) {
        graphics.rows.push_back(
            Cycle("AMBIENT OCCLUSION", &Settings::ambient_occlusion, {{0, "OFF"}, {1, "SSAO"}, {2, "GTAO"}}));
        std::vector<Choice> st;
        for (uint32_t p : {25u, 50u, 75u, 100u, 125u, 150u, 200u}) st.push_back({p, std::to_string(p) + "%"});
        graphics.rows.push_back(Cycle("AO STRENGTH", &Settings::ao_strength, st));
    }
    out.push_back(graphics);

    Section audio{"AUDIO", {}};
    audio.rows.push_back(Cycle("OUTPUT", &Settings::audio_output,
                               {{audio::kOutputAuto, "AUTOMATIC"}, {audio::kOutputStereo, "STEREO"},
                                {audio::kOutputSurround, "5.1 SURROUND"}, {audio::kOutputMono, "MONO"}}));
    out.push_back(audio);

    Section general{"GENERAL", {}};
    general.rows.push_back(Toggle("PAUSE ON FOCUS LOSS", &Settings::pause_on_focus_loss));
    if (g.skip_intros) general.rows.push_back(Toggle("SKIP INTROS", &Settings::skip_intros));
    if (g.persistent_bodies)
        general.rows.push_back(Cycle("PERSISTENT BODIES", &Settings::persistent_bodies,
                                     {{0, "OFF (ORIGINAL)"}, {32, "32"}, {64, "64"}, {128, "128"}, {app::kBodiesAll, "ALL"}}));
    if (g.weapon_tuning)
        general.rows.push_back(Cycle("RECOIL SYSTEM", &Settings::weapon_tuning, {{0, "ORIGINAL"}, {1, "REVISED"}}));
    out.push_back(general);

    // the overlay's Mouse and Keyboard and Controller tabs, but the key bindings (a popup can't wait for a key)
    std::string aim = g.aim_assist_name ? g.aim_assist_name : "Auto-Sighting";
    for (char& c : aim) c = char(std::toupper(uint8_t(c)));
    Section mouse{"MOUSE", {}};
    // a sensitivity (0.1 to 10, the overlay's range) in steps, as hundredths; shown is the step nearest the setting
    auto sensitivity = [](const char* label, float Settings::*field) {
        std::vector<Choice> c;
        auto add = [&](float x) {
            char t[16];
            std::snprintf(t, sizeof t, x == 1.0f ? "%.2f (DEFAULT)" : "%.2f", x);
            c.push_back({uint32_t(std::lround(x * 100)), t});
        };
        add(0.1f);
        for (float x = 0.25f; x < 3.01f; x += 0.25f) add(x);
        for (float x = 3.5f; x < 5.01f; x += 0.5f) add(x);
        for (float x = 6.0f; x < 10.01f; x += 1.0f) add(x);
        return Row{label, [c] { return c; },
                   [c, field](const Settings& s) {
                       uint32_t now = uint32_t(std::lround(s.*field * 100)), best = c[0].value;
                       for (const Choice& o : c)
                           if (std::abs(int(o.value) - int(now)) < std::abs(int(best) - int(now))) best = o.value;
                       return best;
                   },
                   [field](Settings& s, uint32_t v) { s.*field = v / 100.0f; }};
    };
    mouse.rows.push_back(sensitivity("HORIZONTAL SENSITIVITY", &Settings::mouse_x));
    mouse.rows.push_back(sensitivity("VERTICAL SENSITIVITY", &Settings::mouse_y));
    mouse.rows.push_back(Toggle("INVERT X AXIS", &Settings::invert_mouse_x));
    mouse.rows.push_back(Toggle("INVERT Y AXIS", &Settings::invert_mouse_y));
    if (g.aim_assist) mouse.rows.push_back(Toggle(aim.c_str(), &Settings::aim_assist));
    if (g.aim_assist && g.aim_assist_zoom) {
        mouse.rows.push_back(Toggle("TARGET ZOOM", &Settings::auto_zoom));
        mouse.rows.push_back(Toggle("ACQUISITION ICON", &Settings::acquisition_icon));
    }
    out.push_back(mouse);

    Section movement{"MOVEMENT", {}};
    const std::vector<Choice> modes = {{0, "HOLD"}, {1, "TOGGLE"}};
    movement.rows.push_back(Cycle("SLOW WALK", &Settings::slow_walk_mode, modes));
    if (g.movement_modes) {
        std::string run = g.sprint_name ? g.sprint_name : "Sprint";
        for (char& c : run) c = char(std::toupper(uint8_t(c)));
        movement.rows.push_back(Cycle(run.c_str(), &Settings::sprint_mode, modes));
    }
    if (g.walk_speeds)
        movement.rows.push_back(Cycle("WALKING SPEED", &Settings::walk_speed_mode, {{0, "SIMPLE"}, {1, "ADVANCED"}}));
    if (g.lean_modes) {
        movement.rows.push_back(Cycle("LEAN", &Settings::lean_mode, modes));
        if (g.aim_modes) movement.rows.push_back(Cycle("AIM", &Settings::aim_mode, modes));
    }
    out.push_back(movement);

    Section controller{"CONTROLLER", {}};
    controller.rows.push_back(Toggle("VIBRATION", &Settings::vibration));
    controller.rows.push_back(Toggle("INVERT X AXIS", &Settings::pad_invert_x));
    controller.rows.push_back(Toggle("INVERT Y AXIS", &Settings::pad_invert_y));
    if (g.aim_assist) controller.rows.push_back(Toggle(aim.c_str(), &Settings::aim_assist));
    out.push_back(controller);

    // the game's own settings (GameInfo::values: RS3's volumes, Reverb, the marks kept, Language), each at the end of
    // the section the overlay lists it in. When a section's game settings don't all fit (kMaxRows), they all go in
    // "MORE <name>" together, not split across the two (the four marks kept: user, 2026-12-18)
    auto upper = [](std::string s) {
        for (char& c : s) c = char(std::toupper(uint8_t(c)));
        return s;
    };
    std::map<std::string, size_t> wanted, own;  // per section: its game settings, its rows before them
    for (const app::GameValue& v : g.values) wanted[upper(v.section)]++;
    for (const Section& s : out) own[s.name] = s.rows.size();
    for (size_t i = 0; i < g.values.size(); i++) {
        const app::GameValue& v = g.values[i];
        std::string name = upper(v.section);
        auto at = std::find_if(out.begin(), out.end(), [&](const Section& s) { return s.name == name; });
        if (at != out.end() && own[name] + wanted[name] > kMaxRows) {
            std::string more = "MORE " + name;
            auto next = std::find_if(out.begin(), out.end(), [&](const Section& s) { return s.name == more; });
            at = next != out.end() ? next : out.insert(at + 1, Section{more, {}});
        }
        if (at == out.end()) at = out.insert(out.end(), Section{name, {}});
        Row r;
        r.label = upper(v.label);
        // a step's number: names[k], On / Off, or the value lo + k * step in the value's format
        r.choices = [v, upper] {
            std::vector<Choice> c;
            if (v.toggle) return OnOff();
            uint32_t steps = v.step > 0 ? uint32_t(std::lround((v.hi - v.lo) / v.step)) : 0;
            for (uint32_t k = 0; k <= steps && k < 200; k++) {
                char t[64];
                if (v.names) std::snprintf(t, sizeof t, "%s", v.names[k]);
                else std::snprintf(t, sizeof t, v.format ? v.format : "%.2f", v.lo + k * v.step);
                c.push_back({k, upper(t)});
            }
            return c;
        };
        r.get = [v, i](const Settings& s) {
            float x = i < s.values.size() ? s.values[i] : v.def;
            if (v.toggle) return uint32_t(x != 0);
            return uint32_t(std::max(0L, std::lround((x - v.lo) / (v.step > 0 ? v.step : 1))));
        };
        r.set = [v, i](Settings& s, uint32_t k) {
            if (i >= s.values.size()) return;
            s.values[i] = v.toggle ? (k ? 1.0f : 0.0f) : std::clamp(v.lo + k * v.step, v.lo, v.hi);
        };
        at->rows.push_back(std::move(r));
    }
    return out;
}

std::vector<Section>& Sections() {
    static std::vector<Section> s = BuildSections();
    return s;
}

// one page, P_Recomp: row 0 the section (R_Section), rows 1.. the shown section's settings (R_1 ...), relabelled as the
// section changes; a row the section has no setting for is blank and disabled
constexpr const char* kPageName = "P_Recomp";
std::string ButtonName(size_t row) { return row ? "R_" + std::to_string(row) : "R_Section"; }
size_t RowCount() {
    size_t n = 0;
    for (const Section& s : Sections()) n = std::max(n, s.rows.size());
    return n + 1;
}

// a setting changed, as the overlay's Apply does
void Changed(const Settings& before) {
    Settings& s = app::Get();
    if (s.audio_output != before.audio_output) audio::SetOutputMode(s.audio_output);
    app::Save();
    if (s.display_mode != before.display_mode || s.width != before.width || s.height != before.height)
        app::ApplyDisplay();
}

// --- the menu file
size_t Replace(std::string& s, const std::string& from, const std::string& to) {
    size_t p = s.find(from);
    if (p == std::string::npos) return 0;
    s.replace(p, from.size(), to);
    return 1;
}

std::string Between(const std::string& s, size_t from, const char* open, const char* close, size_t* at = nullptr) {
    size_t a = s.find(open, from);
    if (a == std::string::npos) return {};
    size_t b = s.find(close, a);
    if (b == std::string::npos) return {};
    b += std::strlen(close);
    if (at) *at = b;
    return s.substr(a, b - a);
}

// runs of line ends as one (the file has a blank line after every tag), after its first 4 KB, which are kept as they
// are: the load recording patch (below) knows the file by its start
std::string Compact(const std::string& s) {
    std::string out = s.substr(0, std::min<size_t>(s.size(), 4096));
    out.reserve(s.size());
    for (size_t i = out.size(); i < s.size(); i++) {
        if (s[i] == '\r' || s[i] == '\n') {
            size_t j = i;
            while (j < s.size() && (s[j] == '\r' || s[j] == '\n')) j++;
            out += "\r\n";
            i = j - 1;
        } else {
            out += s[i];
        }
    }
    return out;
}

constexpr int kFirstRow = 175, kRowStep = 20;

// set up with the options object
struct State {
    uint32_t options = 0, page = 0, entry = 0;
    bool recomp_open = false;
    std::vector<uint32_t> buttons;                    // per row (0 the section row)
    std::unordered_map<uint32_t, size_t> objects;     // listener object -> row
    size_t section = 0;                               // the one shown
    uint32_t title = 0, popup_place = 0, popup_list = 0, text = 0;
    uint32_t name_label = 0, name_value = 0, name_caption = 0;
} g;
uint32_t g_setting_up = 0;    // the options object while its set-up (0x336D70) runs
uint32_t g_page_handler = 0;  // the handler that set-up gives its sub-pages' buttons (Back, presses)

// Options.mgm as the game has it and with our page (OptionsMenuFile, as the file is first opened)
std::vector<uint8_t> g_options_original, g_options_patched;

}  // namespace

// menus.cpp's MenusFile: Options.mgm with our page added after its last page. Its size stays the game's own: the
// game's boot loads from recordings (System\*.lin) that a menu file of another size puts out of step ("RS3Menus.utx
// contains unrecognizable data", measured 2026-12-18), so the file is compacted (its blank lines dropped) to make the
// room and padded back to its size. False when not changed
bool OptionsMenuFile(std::vector<uint8_t>& data) {

    const std::vector<uint8_t> original = data;
    std::string text(data.begin(), data.end());
    size_t name = text.find("<NAME>P_OptionsInput</NAME>");
    if (name == std::string::npos) return false;
    size_t start = text.rfind("<PAGE>", name), end = text.find("</PAGE>", name);
    if (start == std::string::npos || end == std::string::npos) return false;
    end += 7;
    std::string page = text.substr(start, end - start);
    size_t children = page.find("<CHILDREN>"), last = page.rfind("</CHILDREN>");
    if (children == std::string::npos || last == std::string::npos) return false;
    std::string head = page.substr(0, children + 10), tail = page.substr(last);
    std::string row = Between(page, 0, "<BUTTONINST>", "</BUTTONINST>");
    std::vector<std::string> bars;
    for (size_t at = 0;;) {
        std::string img = Between(page, at, "<IMAGE>", "</IMAGE>", &at);
        if (img.empty()) break;
        bars.push_back(img);
    }
    if (row.empty() || bars.size() != 4) {
        LOGR("options: Options.mgm not as expected (%zu bars), no recomp page", bars.size());
        return false;
    }

    size_t n = RowCount();
    std::string p = head;
    Replace(p, "<NAME>P_OptionsInput</NAME>", std::string("<NAME>") + kPageName + "</NAME>");
    for (size_t r = 0; r < n; r++) {
        std::string b = row;
        Replace(b, "<NAME>InvertMouse</NAME>", "<NAME>" + ButtonName(r) + "</NAME>");
        Replace(b, "<POSITION>43 193</POSITION>",
                "<POSITION>43 " + std::to_string(kFirstRow + int(r) * kRowStep) + "</POSITION>");
        Replace(b, "<UP>YAxisSensitivity</UP>", "<UP>" + ButtonName((r + n - 1) % n) + "</UP>");
        Replace(b, "<DOWN>ControllerVibration</DOWN>", "<DOWN>" + ButtonName((r + 1) % n) + "</DOWN>");
        Replace(b, "<DEFAULT>1</DEFAULT>", r == 0 ? "<DEFAULT>1</DEFAULT>" : "<DEFAULT>0</DEFAULT>");
        p += "\r\n" + b;
    }
    // the frame: the top bars above the first row, the bottom ones under the last
    int top = kFirstRow - 22, bottom = kFirstRow + int(n - 1) * kRowStep + 22;
    for (std::string b : bars) {
        Replace(b, "<TOP>171</TOP>", "<TOP>" + std::to_string(top) + "</TOP>");
        Replace(b, "<BOTTOM>187</BOTTOM>", "<BOTTOM>" + std::to_string(top + 16) + "</BOTTOM>");
        Replace(b, "<TOP>281</TOP>", "<TOP>" + std::to_string(bottom) + "</TOP>");
        Replace(b, "<BOTTOM>297</BOTTOM>", "<BOTTOM>" + std::to_string(bottom + 16) + "</BOTTOM>");
        p += "\r\n" + b;
    }
    p += "\r\n" + tail;

    size_t size = text.size();
    // Clone the last radio button and close the navigation loop through the new entry.
    size_t live = text.find("<NAME>B_Live</NAME>");
    if (live == std::string::npos) return false;
    size_t first = text.rfind("<RADIOBUTTONINST>", live), after;
    if (first == std::string::npos) return false;
    std::string extra = Between(text, first, "<RADIOBUTTONINST>", "</RADIOBUTTONINST>", &after);
    if (!Replace(extra, "<NAME>B_Live</NAME>", "<NAME>B_Recomp</NAME>") ||
        !Replace(extra, "<POSITION>42 247</POSITION>", "<POSITION>42 267</POSITION>") ||
        !Replace(extra, "<UP>B_Sound</UP>", "<UP>B_Live</UP>")) return false;
    text.insert(after, "\r\n" + extra);
    if (!Replace(text, "<UP>B_Live</UP>", "<UP>B_Recomp</UP>") ||
        !Replace(text, "<DOWN>B_Input</DOWN>", "<DOWN>B_Recomp</DOWN>")) return false;

    text.insert(text.rfind("</PAGE>") + 7, "\r\n" + p);
    text = Compact(text);
    if (text.size() > size) {
        LOGR("options: Options.mgm: the recomp page does not fit (%zu bytes over), not added", text.size() - size);
        return false;
    }
    // padded back to the game's size: spaces after our page, between two tags
    size_t pad = text.rfind("</PAGE>") + 7;
    text.insert(pad, size - text.size(), ' ');
    data.assign(text.begin(), text.end());
    g_options_original = original, g_options_patched = data;
    LOGR("options: Options.mgm: the recomp settings page added (%zu rows), the size kept", n);
    return true;
}

namespace {

void SetText(X86Context& ctx, uint32_t button, uint32_t element, const std::string& s) {
    if (!button || !g.text || !Readable(button + 0x28, 4)) return;
    Wide(s.substr(0, 120), g.text);
    Call(ctx, kSetText, {.edi = element}, {R32(button + 0x28), g.text});
}

constexpr uint32_t kState = 0xD0;  // Black Arrow's buttons are 0x6C bigger (menus.cpp)
constexpr uint8_t kEnabled = 0x02;

// the row's label and value as the shown section has them
void ShowRow(X86Context& ctx, size_t row) {
    uint32_t b = g.buttons[row];
    if (!b) return;
    const Section& sec = Sections()[g.section];
    if (row == 0) {
        SetText(ctx, b, g.name_label, "SECTION");
        SetText(ctx, b, g.name_value, sec.name);
        return;
    }
    bool used = row <= sec.rows.size();
    uint8_t& state = Base()[b + kState];
    state = used ? state | kEnabled : state & ~kEnabled;
    if (!used) {
        SetText(ctx, b, g.name_label, "");
        SetText(ctx, b, g.name_value, "");
        return;
    }
    const Row& r = sec.rows[row - 1];
    uint32_t now = r.get(app::Get());
    std::string value = "-";
    for (const Choice& c : r.choices())
        if (c.value == now) value = c.text;
    SetText(ctx, b, g.name_label, r.label);
    SetText(ctx, b, g.name_value, value);
}

void ShowPage(X86Context& ctx) {
    for (size_t r = 0; r < g.buttons.size(); r++) ShowRow(ctx, r);
}

// the options object set up: our page found and prepared, its rows given listeners
void SetUp(X86Context& ctx, uint32_t options) {
    g.options = options;
    g.page = g.entry = 0;
    g.recomp_open = false;
    g.buttons.clear();
    g.objects.clear();
    if (!g.title) {
        g.title = Wide("RECOMP SETTINGS");
        g.popup_place = Alloc(16);
        g.popup_list = Alloc(0x4000);
        g.text = Alloc(256);
        g.name_label = Narrow("L_OptionName");
        g.name_value = Narrow("L_OptionValue");
        g.name_caption = Narrow("Cation");
    }
    // vtables: the popup listener's accept and the button listener's press are the game's own rows' methods (hooked)
    uint32_t popup_vt = Alloc(16), button_vt = Alloc(32);
    if (!popup_vt || !button_vt || !g.popup_list || !g.text) return;
    W32(popup_vt, kRowAccepted), W32(popup_vt + 4, kNothing8b), W32(popup_vt + 8, kNothing8b);
    for (uint32_t i = 0; i < 8; i++) W32(button_vt + i * 4, i == 3 ? kRowPressed : i >= 5 ? kNothing8 : kNothing4);

    uint32_t page = Call(ctx, kFindPage, {.ebx = Narrow(kPageName), .esi = R32(options + kOptionsSet)}, {});
    if (!page) {
        LOGR("options: page %s not in the menus, no recomp settings", kPageName);
        return;
    }
    // (Black Arrow's set-up prepares no pages: Rainbow Six 3's 0x15BFE0 has no call here)
    // our buttons given the sub-pages' handler, as the set-up gives every sub-page's
    if (g_page_handler) Call(ctx, kPageHandler, {.edi = page}, {g_page_handler});
    for (size_t r = 0; r < RowCount(); r++) {
        uint32_t b = Call(ctx, kFindButton, {.ebx = Narrow(ButtonName(r)), .esi = page}, {});
        g.buttons.push_back(b);
        if (!b) {
            LOGR("options: %s not found on %s", ButtonName(r).c_str(), kPageName);
            continue;
        }
        uint32_t obj = Alloc(0x20), slot = Alloc(4);
        if (!obj || !slot) continue;
        W32(obj, popup_vt), W32(obj + 4, button_vt), W32(slot, obj + 4);
        // the listener's own +4 byte: "enabled" (the button skips a listener whose byte is 0: 0x15C3C0 ..; the game's
        // row constructor 0x300240 sets it)
        Base()[obj + 8] = 1;
        // the row press listeners are the button's list at +0x68 (the options set-up, 0x3366F3..0x336727: +0x3C holds
        // another, shared listener)
        Call(ctx, kAddListener, {.edx = slot, .esi = b + 0xD4}, {});
        g.objects[obj] = r;
    }
    g.page = page;
    g.section = std::min(g.section, Sections().size() - 1);
    ShowPage(ctx);
    g.entry = Call(ctx, kFindButton, {.ebx = Narrow("B_Recomp"), .esi = R32(options)}, {});
    if (g.entry) SetText(ctx, g.entry, g.name_caption, "RECOMP SETTINGS");
    LOGR("options: recomp page %08X, %zu rows, extra button %08X", page, g.objects.size(), g.entry);
}

// a row pressed: its choices in the game's popup
void OpenPopup(X86Context& ctx, uint32_t obj) {
    size_t row = g.objects[obj];
    const auto& sections = Sections();
    const Section& sec = sections[g.section];
    std::vector<Choice> choices;
    uint32_t selected = 0;
    if (row == 0) {
        for (size_t s = 0; s < sections.size(); s++) choices.push_back({uint32_t(s), sections[s].name});
        selected = uint32_t(g.section);
    } else {
        if (row > sec.rows.size()) return;
        const Row& r = sec.rows[row - 1];
        choices = r.choices();
        uint32_t now = r.get(app::Get());
        for (size_t i = 0; i < choices.size(); i++)
            if (choices[i].value == now) selected = uint32_t(i);
    }
    uint32_t popup = R32(kPopupObject);
    if (choices.size() < 2 || !popup) {
        LOGR("options: row %zu: no popup (%zu choices, popup %08X)", row, choices.size(), popup);
        return;
    }
    // the list: its header, its items, then their texts
    uint32_t list = g.popup_list, items = list + 16, texts = items + uint32_t(choices.size()) * 16;
    for (size_t i = 0; i < choices.size() && texts + 256 < g.popup_list + 0x4000; i++) {
        std::string t = choices[i].text.substr(0, 60);
        uint32_t item = items + uint32_t(i) * 16;
        Wide(t, texts);
        W32(item, texts), W32(item + 4, uint32_t(t.size() + 1)), W32(item + 8, uint32_t(t.size() + 1)), W32(item + 12, 0);
        texts += (uint32_t(t.size() * 2 + 2) + 3) & ~3u;
    }
    W32(list, items), W32(list + 4, uint32_t(choices.size())), W32(list + 8, 0), W32(list + 12, 0);
    W32(g.popup_place, 0);
    Call(ctx, kPlacePopup, {.esi = g.popup_place, .edi = popup}, {});
    Call(ctx, kShowPopup, {.esi = popup}, {g.popup_place, list, selected, obj});
    LOGR("options: row %zu: popup shown, %zu choices", row, choices.size());
}

// a choice accepted in the popup
void Accepted(X86Context& ctx, uint32_t obj, uint32_t index) {
    size_t row = g.objects[obj];
    const auto& sections = Sections();
    if (row == 0) {  // another section: the rows relabelled for it
        if (index >= sections.size() || index == g.section) return;
        g.section = index;
        ShowPage(ctx);
        LOGR("options: recomp section %s", sections[index].name.c_str());
        return;
    }
    const Section& sec = sections[g.section];
    if (row > sec.rows.size()) return;
    const Row& r = sec.rows[row - 1];
    auto choices = r.choices();
    if (index >= choices.size()) return;
    Settings before = app::Get();
    r.set(app::Get(), choices[index].value);
    Changed(before);
    ShowPage(ctx);
    LOGR("options: %s set to %s", r.label.c_str(), choices[index].text.c_str());
}

}  // namespace

// the options object set up (arg the object; ret 4)
X86_EXTERN_FUNC(__imp__sub_003AD5B0);
X86_FUNC(sub_003AD5B0) {
    uint32_t options = X86_MEM32(ctx.esp + 4);
    g_setting_up = options, g_page_handler = 0;
    __imp__sub_003AD5B0(ctx, base);
    g_setting_up = 0;
    SetUp(ctx, options);
}

// a page's buttons given a handler (edi the page; arg the handler; ret 4). The options set-up gives each sub-page
// one (made by 0x300150, vtable 0x48A998: Back and the presses); the Live page's is kept for ours
X86_EXTERN_FUNC(__imp__sub_00377070);
X86_FUNC(sub_00377070) {
    if (g_setting_up && ctx.edi && ctx.edi == R32(g_setting_up + kOptionsLive)) g_page_handler = X86_MEM32(ctx.esp + 4);
    __imp__sub_00377070(ctx, base);
}

// The native Options listener dispatches by button name. Only our new button
// needs a custom action. The normal Back handler still switches to page 1.
X86_EXTERN_FUNC(__imp__sub_001ABB50);
X86_FUNC(sub_001ABB50) {
    if (g.entry && X86_MEM32(ctx.esp + 4) == g.entry && R32(ctx.ecx + 0x10) == g.options) {
        g.recomp_open = true;
        Call(ctx, 0x003AD0C0, {}, {g.options, kOpenLive});
        ctx.eax = 0;
        ctx.esp += 8;
        return;
    }
    __imp__sub_001ABB50(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_003AD0C0);
X86_FUNC(sub_003AD0C0) {
    if (!g.recomp_open || X86_MEM32(ctx.esp + 4) != g.options) {
        __imp__sub_003AD0C0(ctx, base);
        return;
    }
    uint32_t slot = g.options + kOptionsLive, live = R32(slot);
    W32(slot, g.page);
    __imp__sub_003AD0C0(ctx, base);
    W32(slot, live);
    g.recomp_open = R32(g.options + kOptionsOpen) == kOpenLive;
    // On Back the game clears the pressed state of five radio buttons by name.
    // Apply the same reset to the sixth so its caption remains visible.
    if (!g.recomp_open) Call(ctx, R32(R32(g.entry) + 0x1C), {.ecx = g.entry}, {0});
}

X86_EXTERN_FUNC(__imp__sub_003AAFD0);
X86_FUNC(sub_003AAFD0) {
    if (g.recomp_open && g.title && g.page && ctx.eax == g.options && X86_MEM32(ctx.eax + kOptionsOpen) == kOpenLive) {
        uint32_t keep = ctx.edi;
        ctx.edi = g.title;
        __imp__sub_003AAFD0(ctx, base);
        ctx.edi = keep;
        return;
    }
    __imp__sub_003AAFD0(ctx, base);
}

// a row pressed (ecx the row object's button listener, at +4; arg the button; ret 4)
X86_EXTERN_FUNC(__imp__sub_001AB9F0);
X86_FUNC(sub_001AB9F0) {
    uint32_t obj = ctx.ecx - 4;
    if (g.objects.count(obj)) {
        LOGR("options: row %zu pressed", g.objects[obj]);
        OpenPopup(ctx, obj);
        ctx.eax = 0;
        ctx.esp += 8;  // the return address and the button
        return;
    }
    __imp__sub_001AB9F0(ctx, base);
}

// a popup's choice accepted (ecx the row object; args index, text; ret 8)
X86_EXTERN_FUNC(__imp__sub_001AC2B0);
X86_FUNC(sub_001AC2B0) {
    uint32_t obj = ctx.ecx;
    if (g.objects.count(obj)) {
        Accepted(ctx, obj, X86_MEM32(ctx.esp + 4));
        ctx.esp += 12;  // the return address and two arguments
        return;
    }
    __imp__sub_001AC2B0(ctx, base);
}

// The menus are loaded from load recordings (System\MainMenu.lin, InGameMenu.lin, InGameMPMenu.lin: zlib chunks of
// every file the load read, in order), not from the files: Options.mgm is in MainMenu.lin whole, and the menu parser
// reads it from there a byte at a time (measured 2026-12-18). The recording reader's read (0x17500, vtable 0x451648
// [2]: ecx the reader; args the destination, the length; ret 8): each reader's stream is watched for Options.mgm's
// first kKnown bytes (our copy has them unchanged), and from there on its bytes are given as our copy's
namespace {
constexpr size_t kKnown = 256;

struct Watch {
    size_t matched = 0;  // the bytes of Options.mgm's start just seen, while looking
    size_t at = 0;       // the place in the file, while giving our copy (0: looking)
};
std::unordered_map<uint32_t, Watch> g_watch;
std::vector<size_t> g_fail;  // the start's failure table (KMP)

void Stream(uint8_t* p, uint32_t len, Watch& w) {
    const auto& from = g_options_original;
    const auto& to = g_options_patched;
    if (g_fail.empty()) {
        g_fail.assign(kKnown, 0);
        for (size_t i = 1, k = 0; i < kKnown; i++) {
            while (k && from[i] != from[k]) k = g_fail[k - 1];
            if (from[i] == from[k]) k++;
            g_fail[i] = k;
        }
    }
    for (uint32_t i = 0; i < len; i++) {
        if (w.at) {
            if (p[i] != from[w.at]) {  // not the file after all, or another version of it: left as it is
                LOGR("options: Options.mgm in a load recording differs at %zu: left as it is", w.at);
                w = {};
                continue;
            }
            p[i] = to[w.at];
            if (++w.at == from.size()) {
                LOGR("options: Options.mgm read from a load recording: the recomp settings page put in");
                w = {};
            }
            continue;
        }
        while (w.matched && p[i] != from[w.matched]) w.matched = g_fail[w.matched - 1];
        if (p[i] == from[w.matched]) w.matched++;
        if (w.matched == kKnown) w.matched = 0, w.at = kKnown;
    }
}
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00016F20);
X86_FUNC(sub_00016F20) {
    uint32_t reader = ctx.ecx, dest = X86_MEM32(ctx.esp + 4), len = X86_MEM32(ctx.esp + 8);
    __imp__sub_00016F20(ctx, base);
    if (g_options_patched.size() < kKnown || g_options_patched.size() != g_options_original.size() || !len ||
        !Readable(dest, len))
        return;
    Stream(base + dest, len, g_watch[reader]);
}

// the other recording reader (the read-ahead one, 0x1A0E0: the same arguments), which the menu load uses
X86_EXTERN_FUNC(__imp__sub_00019870);
X86_FUNC(sub_00019870) {
    uint32_t reader = ctx.ecx, dest = X86_MEM32(ctx.esp + 4), len = X86_MEM32(ctx.esp + 8);
    __imp__sub_00019870(ctx, base);
    if (g_options_patched.size() < kKnown || g_options_patched.size() != g_options_original.size() || !len ||
        !Readable(dest, len))
        return;
    Stream(base + dest, len, g_watch[reader]);
}
