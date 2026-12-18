#include <cctype>
#include <string>
#include <string_view>

#include "app/app.h"
#include "audio/audio.h"

// menus.cpp: the menu files' item sizes, read as the game opens them
bool MenusWants(const char* path);
bool MenusFile(const char* path, std::vector<uint8_t>& data);
// movement.cpp: the movement keys set the left stick (walk, run, slowest)
void MovementPad(int port, input::Pad& pad);
// key_icons.cpp: the tutorial's controller highlights onto the keyboard picture
void KeyboardQuads(float* v, uint32_t count, uint32_t floats, int uv, const uint32_t* idx, uint32_t nidx, const float m[16]);
int TeamPanelPlace(const float box[4], float* x);  // team_panel.cpp
bool CrosshairShift(uint64_t texture, const float box[4], float* dx, float* dy);  // freelook.cpp
bool KeyIconSwap(uint64_t key, const float box[4], bool boxed);  // key_icons.cpp: split screen's icons per player
void GameUi(double fps);  // inventory.cpp
uint32_t InventoryExtra2d(const uint8_t* vertices, uint32_t count, uint32_t stride, uint8_t* out, uint32_t max);  // inventory.cpp
bool InventoryShown();  // inventory.cpp

// the movement modes' defaults as the game was (Slow Walk and Run held): set before the settings
// file loads, so they are the defaults the overlay resets to (app::Defaults)
namespace {
const bool kModeDefaults = [] {
    app::Get().sprint_mode = 0;
    return true;
}();
// the lines drawn across the screen while hurt (2d trace, 2026-12-11: taken for a menu's band, they held the HUD at 4:3)
const uint64_t kEffectTextures[] = {0xf19012114cb1f837ull, 0};
// the decal settings' steps (footprints.cpp kDecalScale)
const char* const kDecalSteps[] = {"Original", "4x", "16x", "64x"};
// the overlay's Audio volumes (audio/audio.h): the sound files in d:\Sounds say what a sound is, by name. Banks (.SB2,
// read whole): voices (X_Voices_*, Voices_*), the radio (X_Comm), Music; Ambiences_* ambient; the rest effects (guns,
// Foley, SFX, gadgets, movers; Ambiences_Menus is the menus' music). Streams: HD_Music music; the per language .LS2
// (Sounds\int, fra, ...) the level's speech; the other .SS2 long sounds of the surroundings, ambient. Bank sounds and
// Dare's own streams are sorted by their bank file (src\game\sounds.cpp), the rest by the file they are read from
int SoundCategory(const char* path) {
    std::string name(path);
    size_t slash = name.find_last_of("\\/");
    if (slash != std::string::npos) name = name.substr(slash + 1);
    for (char& c : name) c = char(std::tolower(static_cast<unsigned char>(c)));
    auto has = [&](const char* part) { return name.find(part) != std::string::npos; };
    auto ends = [&](const char* ext) { return name.size() > 4 && name.compare(name.size() - 4, 4, ext) == 0; };
    if (has("music")) return audio::kSoundMusic;
    if (ends(".sb2")) {
        if (has("voices") || name.rfind("x_comm", 0) == 0) return audio::kSoundVoice;
        if (name.rfind("ambiences_menus", 0) == 0) return audio::kSoundMusic;  // the menus' music (Dare streams it)
        if (name.rfind("ambiences", 0) == 0) return audio::kSoundAmbient;
        return audio::kSoundEffects;
    }
    if (ends(".ls2")) return audio::kSoundVoice;
    if (ends(".ss2")) return audio::kSoundAmbient;
    return audio::kSoundOther;
}

// the slider's key for each category, in percent
float SoundLevel(int category) {
    static const char* const kKeys[] = {nullptr, "volume_effects", "volume_ambient", "volume_voice", "volume_music",
                                        "volume_reverb"};
    static int index[audio::kSoundCategories] = {-2, -2, -2, -2, -2, -2};  // -2 not looked up yet, -1 none
    if (category <= 0 || category >= audio::kSoundCategories) return 1.0f;
    if (index[category] == -2) {
        index[category] = -1;
        for (size_t i = 0; i < app::kGame.values.size(); i++)
            if (std::string_view(app::kGame.values[i].key) == kKeys[category]) index[category] = int(i);
    }
    return index[category] < 0 ? 1.0f : app::Value(size_t(index[category])) / 100.0f;
}

// the overlay's Language choices (the launcher's list, in this order) and their Xbox language codes (XC_LANGUAGE): the
// disc has maps, sounds and loading screens in each (Maps\deu, Sounds\fra, ...; int for English)
const char* const kLanguageNames[] = {"English", "French", "German", "Italian", "Spanish"};
uint32_t Language() {
    static const uint32_t kCodes[] = {1, 4, 3, 6, 5};
    for (size_t i = 0; i < app::kGame.values.size(); i++) {
        if (std::string_view(app::kGame.values[i].key) != "language") continue;
        int v = int(app::Value(i) + 0.5f);
        return kCodes[v < 0 || v > 4 ? 0 : v];
    }
    return 1;
}
bool DirectoryRequested() {
    const char* address = std::getenv("RS3_LIVE_SERVER");
    return address && *address;
}
}  // namespace

// what the runtime asks of the game; strings must be set, hooks may stay null
const app::GameInfo app::kGame = {
    .title = L"Tom Clancy's Rainbow Six 3: Black Arrow",            // window and splash
    .short_title = L"Black Arrow",               // message boxes
    .name = L"BlackArrow",                   // window classes, crash dumps, handover event
    .log = "rs3ba",                      // log file prefix
    .settings = "settings.toml",          // settings file beside the exe, or beside the launcher
    .launcher = L"RS3Launcher.exe",       // RS3Launcher.exe above this folder: it holds the compiler and settings both games share
    .title_id = 0x55530037,               // Black Arrow (Rainbow Six 3 0x55530013)
    .splash = L"splash",                  // optional splash.png or splash.bmp beside the exe
    .missing = L"Put the game in the assets folder: its disc image (.iso), or default.xbe with its folders beside it.",
    .images = {{"default.xbe", "BlackArrow"}},  // each recompiled xbe and its exe, for title launches
    .options = {},                        // game settings kept in the settings file
    .fov = 90,                            // widescreen.cpp: the world camera's own, across 4:3 (the overlay's Field of View)
    // widescreen.cpp: play widens to the monitor's shape, the HUD (a fixed-function ortho canvas) kept 4:3 in shape
    // and placed at the sides; the front end and cutscenes are shown 4:3
    .screen_2d = true,
    // the HUD's ammo digits change in place: taken as 2D following the world, the left panel stayed in the middle
    // (2d trace, 2026-12-08)
    .canvas_world = false,
    .canvas_effect_textures = kEffectTextures,  // the damage effect's lines: not a menu
    // with the tutorial box up the game batches HUD pieces from both sides and the middle into one draw: each group
    // in it placed by its own third (2d trace, 2026-12-08)
    .canvas_split = true,
    .canvas_quads = KeyboardQuads,        // key_icons.cpp: the tutorial's highlights onto the keyboard picture
    .canvas_place = TeamPanelPlace,       // team_panel.cpp: the team panel centred or joined (Settings::team_panel)
    .canvas_shift = CrosshairShift,       // freelook.cpp: the crosshair kept on the aim under Free Look
    .team_panel = true,
    .skip_intros = true,                  // hooks.cpp skips the boot movies with Settings::skip_intros
    .overlay_hue = 32,                    // the F10 overlay amber, like the title's gold (GR2's olive otherwise)
    .ambient_occlusion = true,            // ao.cpp: placed between the level's solid and see-through passes
    // the controller as the game binds it (xboxdynamic.umd [Engine.Input], Joy1-16): A Action, B Heat Vision,
    // X Reload, Y Night Vision, Black Team Hold, White Go Code Zulu, LT Primary / Secondary Weapon, RT Fire, D-pad up
    // and down open and close a door gradually, left and right peek, Start Pause, Back Map, left thumb Posture, right
    // thumb Zoom. Keys after GR2's and AARoaS's; mouse look: mouse.cpp; movement keys and their speeds: movement.cpp. Virtual keys: 0x01 left mouse, 0x02 right,
    // 0x04 middle, 0x0D Enter, 0x09 Tab, 0x1B Escape, 0x20 Space, 0x25-0x28 arrows (left, up, right, down), 0xA0 left
    // Shift, 0xA2 left Ctrl
    .key_actions = {{"Move Forward", input::PadTarget::Game, 0, {'W', 0}},
                    {"Move Back", input::PadTarget::Game, 1, {'S', 0}},
                    {"Move Left", input::PadTarget::Game, 2, {'A', 0}},
                    {"Move Right", input::PadTarget::Game, 3, {'D', 0}},
                    {"Fire", input::PadTarget::Analog, 7, {0x01, 0}},
                    {"Zoom", input::PadTarget::Button, 7, {0x02, 0}},
                    {"Action / Select", input::PadTarget::Analog, 0, {'F', 0x0D}},
                    {"Reload", input::PadTarget::Game, 12, {'R', 0}},  // inventory.cpp: a short X press (a reload, never the wheel)
                    {"Switch Weapon", input::PadTarget::Analog, 6, {'X', 0}},  // LT: primary / secondary, and the command menu's Toggle Clear (user: X, beside Z's Zulu)
                    {"Night Vision", input::PadTarget::Analog, 3, {'N', 0}},
                    {"Heat Vision", input::PadTarget::Analog, 1, {'T', 0}},
                    {"Team Hold", input::PadTarget::Analog, 4, {'G', 0}},
                    {"Go Code Zulu", input::PadTarget::Analog, 5, {'Z', 0}},
                    {"Peek Left", input::PadTarget::Game, 6, {'Q', 0x25}},
                    {"Peek Right", input::PadTarget::Game, 7, {'E', 0x27}},
                    {"Open Door Slowly", input::PadTarget::Button, 0, {input::kWheelUp, 0x26}},
                    {"Close Door Slowly", input::PadTarget::Button, 1, {input::kWheelDown, 0x28}},
                    {"Posture", input::PadTarget::Button, 6, {'C', 0xA2}},
                    {"Run", input::PadTarget::Game, 4, {0xA0, 0}},
                    {"Slowest Walk", input::PadTarget::Game, 5, {0x20, 0}},
                    {"Map", input::PadTarget::Button, 5, {0x09, 'M'}},
                    {"Pause Menu", input::PadTarget::Button, 4, {0x1B, 0}},
                    {"Toggle HUD", input::PadTarget::Game, 8, {'H', 0}},  // mouse.cpp: the overlay's Hide HUD
                    {"Free Look", input::PadTarget::Game, 9, {0xA4, 0xA5}},  // freelook.cpp: Alt, left or right
                    {"Fire Mode", input::PadTarget::Game, 10, {'B', 0}},  // firemode.cpp: Single or Auto
                    {"Inventory", input::PadTarget::Game, 11, {0x04, 0}},  // mouse.cpp: the wheel at once (X held, its timer cut)
                    {"Slot 1", input::PadTarget::Game, 13, {'1', 0}},  // inventory.cpp: the primary (the wheel's up)
                    {"Slot 2", input::PadTarget::Game, 14, {'2', 0}},  // the secondary (right)
                    {"Slot 3", input::PadTarget::Game, 15, {'3', 0}},  // the first gadget (down)
                    {"Slot 4", input::PadTarget::Game, 16, {'4', 0}}},  // the second gadget (left)
    // footprints.cpp: how many of each kind of mark the game keeps (its rings), read as a level loads
    .values = {{"decals_footprints", "Footprints Kept", "Graphics", 0, 3, 1, 2, nullptr,
                "How many footprints stay on the ground, the whole team's: the original 32 last about 4 seconds while "
                "walking, 4x about 12, 16x about 45, 64x about 3 minutes. Takes effect when the next level loads.",
                false, kDecalSteps},
               {"decals_bullets", "Bullet Holes Kept", "Graphics", 0, 3, 1, 2, nullptr,
                "How many bullet holes stay on walls and floors (the original 32, newest kept). Takes effect when the "
                "next level loads.",
                false, kDecalSteps},
               {"decals_blood", "Blood Kept", "Graphics", 0, 3, 1, 2, nullptr,
                "How many blood splats and pools stay (the original 16 splats and 8 pools, newest kept). Takes effect "
                "when the next level loads.",
                false, kDecalSteps},
               {"decals_grenades", "Grenade Marks Kept", "Graphics", 0, 3, 1, 2, nullptr,
                "How many grenade scorch marks stay (the original 8, newest kept). Takes effect when the next level "
                "loads.",
                false, kDecalSteps},
               // the volumes by kind of sound (SoundCategory, SoundLevel, top of the file), in the overlay's Audio
               {"volume_effects", "Effects Volume", "Audio", 0.0f, 100.0f, 5.0f, 100.0f, "%.0f%%",
                "Gunfire, explosions, footsteps, doors and the other sounds of the action. 100% is the game's own."},
               {"volume_ambient", "Ambient Volume", "Audio", 0.0f, 100.0f, 5.0f, 100.0f, "%.0f%%",
                "Background ambience: the long sounds of each level's surroundings. 100% is the game's own."},
               {"volume_voice", "Voice Volume", "Audio", 0.0f, 100.0f, 5.0f, 100.0f, "%.0f%%",
                "Your team's, the enemy's and the briefing voices, the radio included. 100% is the game's own."},
               {"volume_music", "Music Volume", "Audio", 0.0f, 100.0f, 5.0f, 100.0f, "%.0f%%",
                "The menu and mission music. 100% is the game's own."},
               {"volume_reverb", "Reverb", "Audio", 0.0f, 100.0f, 5.0f, 100.0f, "%.0f%%",
                "The echo of the surroundings on every sound. 100% is the game's own."},
               {"language", "Language", "General", 0.0f, 4.0f, 1.0f, 0.0f, nullptr,
                "The game's language: text, voices and videos. Takes effect the next start.", false, kLanguageNames}},
    .language = Language,                 // the console's language, read by the game at its start
    .sound_category = SoundCategory,     // the sound files sorted for the Audio volumes (top of the file)
    .sound_level = SoundLevel,
    .aim_assist = true,                   // sway.cpp: Auto-Aim off with the keyboard and mouse (a controller as the Xbox)
    .aim_assist_name = "Auto-Aim",
    .aim_assist_hint = "The game's own aim help: with an enemy inside the crosshair circle, your shots go to their head. Off, your shots go where you aim, with the weapon's normal spread. Keyboard and mouse only: a controller plays as on the Xbox.",
    .aim_assist_zoom = false,
    .movement_modes = true,               // movement.cpp: Slow Walk and Run, Hold or Toggle
    .walk_speeds = true,                  // movement.cpp: Advanced, the scroll wheel steps the walking speed
    .walk_speeds_hint = "Simple: W A S D walk at one speed. Advanced: the scroll wheel steps the walking speed (125 to 250); beside a door it opens and closes the door instead.",
    .input_devices = true,                // split screen: the overlay's Input Devices, as Ghost Recon 2
    .input_players = 2,                   // the game's split screen is 2 players (user, 2026-12-14)
    .sprint_name = "Run",
    .lean_modes = true,                   // mouse.cpp / movement.cpp: Lean, Hold or Toggle (default Toggle, the game's)
    .aim_modes = false,                   // the zoom stays the game's own steps
    .lean_hint = "Hold: lean while the key is held; letting go stands up. Holding the other key goes across through the "
                 "middle, only while it is held. Toggle: a press leans, the same key again stands up, the other key "
                 "stands up too.",
    .persistent_bodies = true,            // mouse.cpp: the newest N bodies kept (the game deletes a body 60 frames undrawn)
    .persistent_bodies_hint = "How many dead bodies stay on the map, newest first. Off: the original, where a body "
                              "is removed about a second after it is out of view.",
    // Reload (X) held opens the inventory, picked with the D-pad (the game's xboxdynamic.umd: Joy3=Reload, its hold the
    // inventory). From the keyboard the Inventory key (middle mouse) presses X and opens it at once (mouse.cpp), R only
    // a short press (inventory.cpp); while the wheel is up the mouse's way holds the nearest D-pad direction and the
    // view stays still (core/keyboard.cpp)
    // Action (A) held opens the command menu (R6InteractionCircumstantialAction: the same wheel, a D-pad press picks,
    // the right trigger toggles Zulu): F held does the same, the mouse pointing (user, 2026-12-11)
    .radial_menu_analogs = 1 << 0 | 1 << 2,
    .radial_menu_action = 11,             // the Inventory key (middle mouse) holds X too and the wheel open; mouse.cpp opens it at once
    .radial_menu_action_analog = 2,
    .radial_menu_dpad = true,
    .radial_menu_shown = InventoryShown,  // inventory.cpp: the wheel drawn lately
    .radial_pick_on_release = true,       // the game picks as a direction is pressed: from the keyboard on R's release (inventory.cpp)
    .extra_2d = InventoryExtra2d,         // inventory.cpp: the game's lit segment where the mouse points
    .patch_file = MenusFile,              // reads the .mgm files; the texts file: PRESS ENTER, X Quit
    .patch_wants = MenusWants,            // the .mgm files and System\xboxdynamic.umd
    .load = nullptr,                     // reads more from the settings file's toml::table
    .save = nullptr,                      // writes more into it
    .init = nullptr,                      // after the settings load, before the window and boot
    .loaded = nullptr,                    // image in memory, before its entry point runs
    .window = nullptr,                    // the game window is up
    .message = nullptr,                   // window messages first; true takes one
    .ui = GameUi,                         // firemode.cpp: the fire mode under the crosshair
    .pad = MovementPad,                   // movement.cpp: the movement keys on the left stick
    .rumble = nullptr,                    // changes a rumble before it is set
    .texture_swap = KeyIconSwap,          // key_icons.cpp: split screen, the keyboard icons on its player's view only
    .issues = L"https://github.com/PepperBelly01/RS3-XBERecomp/issues/new",  // opened after a bug report (F10, a crash)
    .network_link = app::SystemLinkRequested() || DirectoryRequested(),
};
