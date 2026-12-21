#pragma once
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "core/input.h"
#include "app/live.h"

// the host side: window, settings
namespace app {

enum class DisplayMode : uint32_t { Fullscreen, Borderless, Windowed };
inline constexpr uint32_t kFpsCapRefresh = 1;  // fps_cap: the monitor's refresh rate
inline constexpr uint32_t kBodiesAll = 0xFFFF;  // persistent_bodies: every body stays
// aspect: auto follows the output's shape; 4:3 shows the frame pillarboxed and the console reports a 4:3 TV; the wider
// ones show the 3D view that wide (letterboxed on a narrower output, pillarboxed on a wider one) with the 2D kept 4:3
inline constexpr uint32_t kAspectAuto = 0, kAspect4x3 = 1, kAspect16x9 = 2, kAspect16x10 = 3, kAspect21x9 = 4,
                          kAspect32x9 = 5;
// hud_width: where the HUD's side pieces sit on a frame wider than 16:9
inline constexpr uint32_t kHudEdges = 0, kHud16x9 = 1;
// team_panel: centred with its edge under the player's panel trimmed, or joined to that panel at the left as on 4:3
inline constexpr uint32_t kTeamCentred = 0, kTeamJoined = 1;
// GameInfo::canvas_place's answers
inline constexpr int kPlaceNone = 0, kPlaceLeft = 1, kPlaceCentre = 2, kPlaceRight = 3;
// what a console controller port has plugged in (Settings::players, the overlay's Input Devices): the keyboard and
// mouse, a controller (its slot 0-3: the lowest free one when it was plugged in), both or neither. A device sits on
// one port only, and player 1 never has none.
inline constexpr int kPlayers = 4;
struct PlayerDevices {
    bool keyboard = false;
    int8_t pad = -1;  // controller slot, -1 none
    bool operator==(const PlayerDevices&) const = default;
};

struct Settings {
    DisplayMode display_mode = DisplayMode::Borderless;
    uint32_t width = 0, height = 0;  // 0 is the desktop mode
    uint32_t render_percent = 100;   // of the output height
    uint32_t aspect = 0;             // kAspectAuto, kAspect4x3, kAspect16x9, kAspect16x10, kAspect21x9 or kAspect32x9
    uint32_t hud_width = kHudEdges;  // kHudEdges: at the frame's sides; kHud16x9: within a 16:9 area in the middle
    uint32_t team_panel = kTeamCentred;  // Rainbow Six 3's team panel on a wide frame (GameInfo::team_panel)
    uint32_t fov = 0;                // horizontal degrees on a 4:3 frame, 0 the game's own (GameInfo::fov)
    uint32_t fps_cap = kFpsCapRefresh;  // 0 unlimited, kFpsCapRefresh the monitor's refresh rate (the default)
    bool vsync = true;
    bool hdr_output = true;          // HDR10 on a display with Windows HDR on (gpu/d3d12.cpp); SDR elsewhere
    bool fps_counter = false;        // frames a second, top left
    bool hide_hud = false;           // the 2D over the 3D view is not drawn (GameInfo::screen_2d)
    bool skip_intros = false;        // the boot movies, for a game whose hooks honour it (GameInfo::skip_intros)
    bool pause_on_focus_loss = true;  // the game and its sound wait while the window is in the background (focus_pause.cpp)
    // settings.toml's developer_mode = true alone shows the overlay's Developer section (testing aids, not for
    // players: written back only while on). god_mode lasts the session, never saved
    bool developer_mode = false;
    bool god_mode = false;
    uint32_t aniso = 0;              // 0 as the game asks
    bool smaa = false;               // SMAA over the finished frame, HUD included
    uint32_t msaa = 0;               // samples a pixel of the scene, 0 off (2, 4 or 8)
    uint32_t ambient_occlusion = 0;  // 0 off, 1 SSAO, 2 GTAO (GameInfo::ambient_occlusion)
    // mouse look: times the mouse's raw counts, each axis (GameInfo::mouse_y_ratio evens out the game's own)
    float mouse_x = 1.0f, mouse_y = 1.0f;
    bool invert_mouse_x = false, invert_mouse_y = false;
    // the game's own aim help: this game's Auto Sighting option (GameInfo::aim_assist). Off by default: in Rainbow Six
    // 3 and Black Arrow it applies to the keyboard and mouse only, a controller keeps it as on the Xbox (user, 2026-12-17)
    bool aim_assist = false;
    bool acquisition_icon = true;  // the game's marker over a target: this game's Acquisition Icon option (GameInfo::aim_assist)
    bool auto_zoom = true;   // the game's zoom onto a target shown, with aim assist on or off (GameInfo::aim_assist)
    // with auto_zoom: the mouse's turn slowed by the zoom onto a target, zoom_sensitivity_percent of the way to keeping
    // the picture's speed on screen (the game as it was: on, 100); off, the turn keeps its speed from before the zoom
    bool zoom_sensitivity = false;
    uint32_t zoom_sensitivity_percent = 100;
    // the keyboard's movement keys (GameInfo::movement_modes): 0 the key held, 1 a press switches it on and off
    uint32_t slow_walk_mode = 0;
    uint32_t sprint_mode = 1;  // the game's own: a toggle
    uint32_t lean_mode = 1;    // a press leans, the same again stands up
    uint32_t aim_mode = 0;     // the game's own: aims while held
    // the walking speed (GameInfo::walk_speeds): 0 Simple, the movement keys' one speed; 1 Advanced, the scroll wheel
    // steps it
    uint32_t walk_speed_mode = 0;
    // per GameInfo::key_actions, its two keys (input::KeyName codes, 0 none); filled with the defaults at load
    std::vector<std::array<uint16_t, 2>> keys;
    std::vector<float> values;  // the game's own sliders (GameInfo::values), in its order
    bool vibration = true;
    bool pad_invert_x = false, pad_invert_y = false;  // the look stick
    // each console port's devices, by port: the console's own way by default (the keyboard with controller 1 on port 1,
    // controllers 2-4 on ports 2-4)
    std::array<PlayerDevices, kPlayers> players = {{{true, 0}, {false, 1}, {false, 2}, {false, 3}}};
    uint32_t ao_strength = 50;       // percent of the occlusion's darkening, 25 to 200 (50 looked right in play)
    uint32_t grass_distance = 100;   // percent of the game's own grass fade distance (GameInfo::grass_distance)
    uint32_t persistent_bodies = 0;  // dead soldiers kept: 0 the game's own, kBodiesAll every one (GameInfo::persistent_bodies)
    uint32_t weapon_tuning = 0;  // 0 the game's weapon values, 1 weapon_tuning.ini's over them (GameInfo::weapon_tuning)
    bool custom_textures = true;     // images in textures\replacement\ beside the exe replace the game's
    bool dump_textures = false;      // each texture once into textures\dumps\ beside the exe
    bool flicker_log = false;        // 3D pieces missing for a few frames logged (gpu/d3d12.cpp flicker)
    uint32_t texture_dump_format = 0;  // 0 PNG, 1 DDS
    uint32_t audio_output = 0;         // audio::kOutputAuto, Stereo, Surround or Mono
    live::Config live_account{.enabled = true, .guest = true};
    bool live_direct = true, live_upnp = true;
    bool live_offline = false;
    std::string join_ip;                   // co-op: a host past the LAN the system link search also asks
    bool operator==(const Settings&) const = default;
};

Settings& Get();
const Settings& Defaults();  // the settings before the file loaded: the SDK's, with the game's own defaults
float Value(size_t i);  // GameInfo::values[i] as set (its default before the settings load)
void Load();
void Save();
void ApplyKeys();  // Settings::keys into the input layer
void LogSettings();  // every setting, as the settings file has them
void LogSystem();    // the machine and the settings, at a run's start
void ApplyDisplay();  // any thread
struct Mode {
    uint32_t width, height;
};
Mode Desktop();
Mode Output();
float RenderScale(uint32_t guest_height);
// tangent of the fov setting's half angle over that of the game's own (GameInfo::fov); 1 on the game's
float FovScale();
// the console reports a widescreen TV and the frame is shown wide (WideAspect), else 4:3 as on a 4:3 TV: the aspect
// setting, or on auto an output 3:2 or wider
bool Widescreen();
// the wide frame's shape, width over height: 16/9, 16/10, 64/27 (21:9), 32/9, or on auto the output's own
float WideAspect();
// a 4:3 shape's width on the wide frame, as a share of it: (4/3) / WideAspect (0.75 on 16:9)
float Narrow();
// how far out the HUD's side anchors sit, as a share of the frame's half width: 1 the frame's sides, less with
// hud_width 16:9 on a wider frame
float HudExtent();

// Only supervised dedicated hosts report game-loop and listing progress.
bool Supervised();
void DedicatedPulse(bool confirmed);
std::filesystem::path ExeDir();
// the launcher's folder when GameInfo::launcher is in the folder above this exe, else ExeDir: the compiler and the
// settings file
std::filesystem::path SharedDir();
// the game in assets (game_files.cpp): its folder and this executable's xbe, from the extracted files or a disc
// image (.iso), which it mounts as D:; false after telling the player what is missing
struct GameFiles {
    std::filesystem::path dir;
    std::vector<uint8_t> xbe;
};
bool FindGame(GameFiles& game);
// another game in the same assets folder (a release of several), by its xbe's title id: its extracted files' folder
// or its disc image (one is set); false when it is not there. For borrowing that game's files (Ghost Recon 2's blood
// from Summit Strike's disc)
bool FindOtherGame(uint32_t title_id, std::filesystem::path& dir, std::filesystem::path& iso);
// a file of that game by its path on the disc (backslashes), from either
bool ReadOtherGameFile(const std::filesystem::path& dir, const std::filesystem::path& iso, const char* path,
                       std::vector<uint8_t>& out);
std::string Sha1(const std::vector<uint8_t>& data);  // lower case hex
// the recompiled code, <exe>.dll, built from the game in assets when missing or out of date (game_code.cpp) and
// loaded; false after telling the player why the game cannot start, or when they chose not to start it yet
bool PrepareGameCode(const GameFiles& game);
int Instance();  // --instance N on the command line, 0 without: a second copy on this PC for system link tests
inline bool SystemLinkRequested() {
    const char* lan = std::getenv("RS3_SYSTEM_LINK");
    return Instance() > 0 || (lan && lan[0] == '1' && lan[1] == '\0');
}
void* Window();  // HWND
void WaitWhileUnfocused();  // focus_pause.cpp: the game thread, at its Swap
// the window's display has Windows HDR on (told by the renderer each time it looks): the overlay says when HDR Output
// cannot apply
void SetHdrDisplay(bool on);
bool HdrDisplay();
// boot splash: GameInfo::splash .bmp or .png beside the exe, up before the game window
bool OpenSplash();        // window thread, at launch; false without one, and the game window opens at once
void SplashFirstFrame();  // the game's first Swap: waits out the splash's minimum, then opens the game window
void CloseSplash();       // window thread
void OpenGameWindow(bool apply = true);  // any thread but the window thread's; returns once the window is up
// relaunched: the previous instance keeps its window up until this one has shown its first frames (handover.cpp)
bool StartHandover();   // window thread, at launch; true: the game window starts hidden
bool HandingOver();
void FinishHandover();  // any thread but the window thread's: opens the game window, lets the old instance go

// held around ImGui: the window thread's messages and the renderer's frame
std::recursive_mutex& UiLock();

// F10 settings overlay (menu.cpp): while open the game's controllers read idle. Its text is kMenuFontPx on a 720
// line frame, scaled with the frame's height
inline constexpr float kMenuFontPx = 13.0f;
bool MenuOpen();
void ToggleMenu();
void DrawMenu(double fps);  // each frame inside the ImGui frame, UiLock held; also the FPS counter

// what the game repo defines once
struct Option {  // a setting in the settings file, flag or value
    const char* key;
    bool* flag;
    uint32_t* value;
};
// a slider of the game's own in the overlay, kept in the settings file (Settings::values); the game side reads
// app::Value(i)
struct GameValue {
    const char* key;      // in the settings file
    const char* label;    // in the overlay
    const char* section;  // the overlay section it is listed under (a new one after the Recomp tab's own)
    float lo, hi, step, def;
    const char* format;   // printf, for the value shown (\"%.2f\")
    const char* hint;
    // On / Off instead of a slider (lo 0, hi 1, def 0 or 1): Value(i) is 1 or 0, saved as true or false
    bool toggle = false;
    // named steps instead of the number (lo 0, step 1: Value(i) the index, names[i] shown), or nullptr
    const char* const* names = nullptr;
};
struct GameInfo {
    const wchar_t* title;        // window and splash
    const wchar_t* short_title;  // message boxes
    const wchar_t* name;         // window classes, crash dumps, handover event
    const char* log;             // log prefix
    const char* settings;        // settings file beside the exe (beside the launcher, when there is one)
    // a launcher exe in the folder above this one (one release of several games): the compiler and the settings
    // file sit beside it, shared by the games. Null or not there: both beside this exe
    const wchar_t* launcher = nullptr;
    // the xbe's title id: a copy in assets with another one is another game (one assets folder for several), passed
    // over, not offered as another release. 0 offers any
    uint32_t title_id = 0;
    const wchar_t* splash;       // .bmp or .png beside the exe
    const wchar_t* missing;      // message when neither the game files nor a disc image are found
    std::vector<std::pair<const char*, const char*>> images;  // xbe file name, executable name
    std::vector<Option> options;
    // the game's horizontal field of view in degrees, for the overlay's Field of View; 0: the game has no such
    // setting (its hooks apply app::FovScale)
    float fov = 0;
    // the HUD, menus and text are screen space (XYZRHW) 2D made for 4:3: kept so on a 16:9 frame, and hideable
    // (gpu/screen2d.h)
    bool screen_2d = false;
    // ... and its 2D drawn by vertex programs instead: with v0 null, whether a draw under hardware vertex constants vsc
    // is 2D (screen_space: its program writes oPos with no dp4); else where vertex position v0 lands in clip space
    // (x, y over -1..1). Null: program draws count as 3D
    bool (*canvas_program)(const float (*vsc)[4], bool screen_space, const float* v0, float* clip) = nullptr;
    // a canvas program draw the game places in the 3D view itself (a marker over the world, its position from the
    // game's own projection): true keeps its position and narrows its shape about its own middle. texture: its stage 0
    // key (texturedumper), uv: its texture coordinates' box (u0, v0, u1, v1; empty when unread), box: its clip box
    bool (*canvas_tag)(uint64_t texture, const float* uv, const float* box) = nullptr;
    // a 2D piece whose middle is this far from the screen's (clip space, 1 = the edge) goes to that side; nearer stays
    // centred. A third suits a HUD in the corners; a game whose middle menus reach further out wants more
    float canvas_side = 1.0f / 3;
    // a panel nearly as big as the screen but inset from its edges (a pause menu over play) starts a menu: kept 4:3
    // in the middle with the rest of the frame's 2D
    bool canvas_inset_menu = false;
    // 2D that moves from frame to frame (or light added) follows the world (name tags, flares): centred. Off for a
    // game whose HUD moves pieces itself (a radar's markers turning, ammo digits changing): they keep their side
    bool canvas_world = true;
    // 2D pieces are grouped into runs by draw order and keep last frame's anchor (an element's box and text move
    // together). Off: each piece goes by its own middle alone, for a HUD with a large layer among its pieces that
    // every piece touches (Ghost Recon 2: its radar and ammo were pulled into the middle with it)
    bool canvas_runs = true;
    // a band across the screen starts a menu (a pause menu's dimmed strip). Off for a game whose menus are told by
    // canvas_inset_menu and whose overlays are drawn in bands (Ghost Recon 2's scope: the HUD went to the middle)
    bool canvas_band_menu = true;
    // textures whose bands across the screen never start a menu (an effect over play: Rainbow Six 3's lines when hurt
    // held the HUD at 4:3). A list ended by 0
    const uint64_t* canvas_effect_textures = nullptr;
    // a fixed function canvas draw (orthographic, Unreal's HUD) holding pieces far apart is split: each group of
    // touching pieces placed by its own third, on the CPU (screen2d::PlaceOrtho). Rainbow Six 3 batches the left
    // panel's icon and bar with the middle's prompts into one draw while its tutorial box is up: placed as one, they
    // went to the middle (2d trace, 2026-12-08)
    bool canvas_split = false;
    // Fixed-function orthographic draws (the 2D canvas) are assembled on the CPU and their vertices handed here
    // first, before any placing. Arguments:
    //   v: count vertices, floats per vertex each, the position at float 0
    //   uv: the first texture coordinate's float, -1 for none
    //   idx: nidx indices, none for a plain list
    //   m: world x view x projection
    // The game may move pieces. Rainbow Six 3 sends the tutorial's controller highlights onto its keyboard picture
    // this way (key_icons.cpp, 2026-12-09).
    void (*canvas_quads)(float* v, uint32_t count, uint32_t floats, int uv, const uint32_t* idx, uint32_t nidx,
                         const float m[16]) = nullptr;
    // where a 2D element goes on a wide frame, the game's say (canvas_split games): box x0, y0, x1, y1 in 4:3 clip
    // space (y up). Asked for each draw (x null) and for each vertex of a split draw's piece (x its position, which
    // the game may change). kPlaceNone leaves it to the rules. Rainbow Six 3's team panel (2026-12-10)
    int (*canvas_place)(const float box[4], float* x) = nullptr;
    // a fixed function orthographic 2D draw over the 3D view moved by dx, dy (clip space of the shown frame, y up) when
    // true, picked by its stage 0 texture's key and its box (clip space, y up, before placing; empty 0s when
    // unread). Rainbow Six 3's crosshair kept on the aim under Free Look (2026-12-10)
    bool (*canvas_shift)(uint64_t texture, const float box[4], float* dx, float* dy) = nullptr;
    bool team_panel = false;  // the game honours Settings::team_panel: the overlay offers it
    bool skip_intros = false;  // the game's hooks skip its boot movies with Settings::skip_intros: the overlay offers it
    // the F10 overlay's colour: its olive tones turned to this hue in degrees (210 a blue), their lightness and
    // greyness kept; below 0 the olive as it is
    float overlay_hue = -1;
    // the highest frame rate the game's timing holds up at, 0 for none: Pace and the overlay keep under it
    uint32_t max_fps = 0;
    bool ambient_occlusion = false;  // the game's hooks call d3d::Occlusion: the overlay offers it
    float ao_radius = 80.0f;         // AO reach in world units, about 1.5 m: Unreal units by default (metres: 1.5)
    // draws since arming before a depth clear ends the world (a sky pass with its own clear comes first in AARoaS)
    uint32_t ao_world_draws = 48;
    // 3D sounds past their max distance fade out (over another quarter of it) instead of holding the level they had
    // there, as DS3D does: Ghost Recon 2's distant battle (~60 voices ~400 m off, max 100) is silent on the console
    bool sound_fade_past_max = false;
    // AO is worked out where the world's depth is done but laid over the scene only at the world's end, smoke held up
    // to then and faded out of it (d3d8.cpp SmokeMask): Ghost Recon 2's mortar smoke came after the AO's moment
    bool ao_smoke_mask = false;
    // the world's vertex programs fog by distance from the camera, linear from start to end held in this constant
    // register (hardware numbering: x start, y end; -1: not known): AO fades by it as by fixed function fog. Ghost
    // Recon 2: 13 (its programs: oFog = (distance - c13.y) / (c13.x - c13.y); 105 to 140 m clear, 7 to 70 m in mortar
    // smoke, where AO showed through the haze at full strength; user, 2026-11-26)
    int ao_program_fog = -1;
    // keyboard and mouse on controller port 0: the overlay's keyboard list with its defaults (core/input.h); empty:
    // none
    std::vector<input::KeyAction> key_actions;
    std::vector<GameValue> values;  // the game's own sliders, listed on the Recomp tab
    // the console's language setting (XC_LANGUAGE: 1 English, 3 German, 4 French, 5 Spanish, 6 Italian), which the
    // game reads at its start. Null: English
    uint32_t (*language)() = nullptr;
    // the game's sound volumes (audio/audio.h): the category of a file it reads its sounds from (an audio::SoundCategory,
    // kSoundOther for any other file), and a category's level (1 as the title set it). Null: not sorted, all at 1
    int (*sound_category)(const char* xbox_path) = nullptr;
    float (*sound_level)(int category) = nullptr;
    float mouse_y_ratio = 1.0f;  // vertical mouse look over horizontal, for the game's own difference between them
    bool aim_assist = false;     // the game's hooks can turn its aim assist off (Settings::aim_assist): the overlay offers it
    // its toggle's name and hint (nullptr: GR2's Auto-Sighting), and whether the Target Zoom options follow it
    const char* aim_assist_name = nullptr;
    const char* aim_assist_hint = nullptr;
    bool aim_assist_zoom = true;
    bool movement_modes = false;  // the game side honours Settings::sprint_mode: the overlay offers it
    bool walk_speeds = false;  // the game side honours Settings::walk_speed_mode (the wheel's steps): the overlay offers it
    const char* walk_speeds_hint = nullptr;
    // the game has split screen: the overlay's Input Devices sets each port's devices (Settings::players; the default
    // mapping applies either way)
    bool input_devices = false;
    int input_players = kPlayers;  // how many players its split screen takes: the overlay lists that many (Black Arrow 2)
    const char* sprint_name = "Sprint";  // its name in the overlay (and the game's word for it)
    bool lean_modes = false;  // the game side honours Settings::lean_mode and aim_mode: the overlay offers them
    bool aim_modes = true;    // with lean_modes: Aim offered too (false: Lean alone, the game's aim its own)
    const char* lean_hint = nullptr;  // the overlay's Lean hint for this game (nullptr: the common one)
    bool grass_distance = false;  // the game side honours Settings::grass_distance: the overlay offers it
    bool persistent_bodies = false;  // the game side honours Settings::persistent_bodies: the overlay offers it
    const char* persistent_bodies_hint = nullptr;  // its overlay hint for this game (nullptr: Ghost Recon 2's)
    bool weapon_tuning = false;  // the game side merges weapon_tuning.ini with Settings::weapon_tuning: the overlay offers it
    // a radial menu (the weapon wheel) opened by holding the key that presses this analog button (0 A ... 3 Y), -1
    // none: while it is held the mouse points the left stick instead of looking around
    int radial_menu_analog = -1;
    // more buttons that hold such a menu open, a bit each (1 << analog index), as radial_menu_analog
    uint8_t radial_menu_analogs = 0;
    // a Game key action that also presses this analog button and holds such a menu open (Rainbow Six 3's Inventory
    // key: the game side opens the wheel at once, input::RadialActionHeld); -1 none
    int radial_menu_action = -1;
    int radial_menu_action_analog = -1;
    // of those, the buttons whose tap does something of its own (GR2's A: Reload): from the keyboard they press only
    // once held 300 ms (a quicker tap is a short press), so a tap never opens the menu at high frame rates; the others
    // open at once (core/keyboard.cpp)
    uint8_t radial_tap_analogs = 0;
    // ... and how long each one is held first, by analog button, ms (0: 300)
    uint16_t radial_hold_ms[8] = {};
    // the menu is worked with the D-pad (GR2's inventory and command menus): the mouse's way holds that D-pad direction
    // (the nearest of four) instead of the left stick, and the movement keys still move
    bool radial_menu_dpad = false;
    // the game says whether its hold menu is on screen (Rainbow Six 3: the wheel drawn lately): when set, the menu's key
    // counts as holding it open only while it is, so the key presses its button at once (no radial_tap_analogs wait)
    // and a quick tap (Reload) neither stops mouse look nor sends a direction as it is let go
    bool (*radial_menu_shown)() = nullptr;
    // ... and the game picks as soon as a D-pad direction is pressed, with no highlight of its own (Rainbow Six 3's
    // inventory): from the keyboard the direction the mouse points is sent only as the menu's key is let go, the game
    // side showing where it points meanwhile (input::RadialDirection)
    bool radial_pick_on_release = false;
    // a 2D draw from a vertex buffer (a triangle list, fixed function under an orthographic projection): the game may
    // add triangles to it, drawn straight after with the same state and texture (Rainbow Six 3's inventory wheel: its
    // own lit segment where the mouse points). Given the draw's vertices, writes up to max of its own (stride bytes
    // each) to out and returns how many; null or 0: none (d3d8.cpp)
    uint32_t (*extra_2d)(const uint8_t* vertices, uint32_t count, uint32_t stride, uint8_t* out, uint32_t max) = nullptr;
    // a file of the game's disc (its path there, as asked for) the game changes: true when it did. Asked once a file,
    // the first time it is opened; the result is kept in overrides\ beside the exe and read instead (kernel/files.cpp)
    bool (*patch_file)(const char* disc_path, std::vector<uint8_t>& data) = nullptr;
    // the disc files patch_file may change, asked first (cheap): only those are read whole to offer it. Null: every
    // file is offered (each read whole the first time it is opened: a slow start with large sound banks and movies)
    bool (*patch_wants)(const char* disc_path) = nullptr;
    // the settings file's toml::table, for what options cannot hold
    void (*load)(const void* table);
    void (*save)(void* table);
    void (*init)();                // after the settings load, before the window and boot
    void (*loaded)();              // image in memory, before its entry runs
    void (*window)(void* hwnd);    // the game window is up, before boot
    // window thread, each message after ImGui's; true returns result instead of the host's handling
    bool (*message)(void* hwnd, uint32_t msg, uintptr_t wp, intptr_t lp, intptr_t* result);
    void (*ui)(double fps);        // each frame inside the ImGui frame, UiLock held
    void (*pad)(int port, input::Pad& pad);  // a polled pad before the game gets it
    void (*rumble)(int port, uint16_t& left, uint16_t& right);
    // a draw of a texture the pack replaces (its group on): true draws the replacement, false the game's own. box is
    // the draw's place on the game's 4:3 canvas (clip space, y up; screen2d::CanvasBox), boxed false when unknown.
    // Split screen's button icons: the keyboard's sheet for the keyboard player's prompts only (Ghost Recon 2).
    // Render thread; null draws every replacement
    bool (*texture_swap)(uint64_t key, const float box[4], bool boxed);
    // xbe file name, SHA-1: other releases the executable runs, each from its own [xbe] named config
    std::vector<std::pair<const char*, const char*>> releases;
    // the project's "new issue" page, opened after a bug report is made (core/report.cpp); null opens nothing
    const wchar_t* issues = nullptr;
    // the network cable as XNetGetEthernetLinkStatus answers: false, none (a port with no network play: the game greys
    // its own System Link and the like, as a console with no cable does)
    bool network_link = true;
};
extern const GameInfo kGame;

// sleeps out the rest of the frame for the fps cap
void Pace();

}  // namespace app
