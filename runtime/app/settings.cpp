// the settings file beside the exe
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
#include <fstream>
#include <mutex>
#include <random>
#include <sstream>

#include <toml++/toml.hpp>

#include "app/app.h"
#include "audio/audio.h"
#include "core/log.h"

namespace app {

namespace {

const char* kModes[] = {"fullscreen", "borderless", "windowed"};

std::filesystem::path File() { return SharedDir() / kGame.settings; }

// "Move Forward" as move_forward
std::string KeySlug(const char* name) {
    std::string out;
    for (const char* c = name; *c; c++) {
        if (std::isalnum(uint8_t(*c))) out += char(std::tolower(uint8_t(*c)));
        else if (!out.empty() && out.back() != '_') out += '_';
    }
    while (!out.empty() && out.back() == '_') out.pop_back();
    return out;
}

// a port's devices in the settings file: "keyboard", "controller2", "keyboard+controller1" or "none"
std::string DevicesName(const PlayerDevices& p) {
    std::string name = p.keyboard ? "keyboard" : "";
    if (p.pad >= 0) name += (name.empty() ? "controller" : "+controller") + std::to_string(p.pad + 1);
    return name.empty() ? "none" : name;
}

PlayerDevices ParseDevices(const std::string& name, PlayerDevices fallback) {
    PlayerDevices p;
    p.keyboard = name.find("keyboard") != std::string::npos;
    if (size_t at = name.find("controller"); at != std::string::npos && at + 10 < name.size()) {
        int n = name[at + 10] - '0';
        if (n >= 1 && n <= kPlayers) p.pad = int8_t(n - 1);
    }
    return p.keyboard || p.pad >= 0 || name == "none" ? p : fallback;
}

std::string PlayerKey(int player) { return "player" + std::to_string(player + 1); }

// a device on one port only (the first to name it keeps it), and player 1 never has none: the first port with any
// device swaps to port 1, or with none at all the default comes back
void LoadPlayers(const toml::table& t, std::array<PlayerDevices, kPlayers>& players) {
    for (int i = 0; i < kPlayers; i++) {
        PlayerDevices& p = players[size_t(i)];
        p = ParseDevices(t[PlayerKey(i)].value_or(DevicesName(p)), p);
        for (int j = 0; j < i; j++) {
            if (players[size_t(j)].keyboard) p.keyboard = false;
            if (p.pad >= 0 && players[size_t(j)].pad == p.pad) p.pad = -1;
        }
    }
    auto used = [](const PlayerDevices& p) { return p.keyboard || p.pad >= 0; };
    auto first = std::find_if(players.begin(), players.end(), used);
    if (first == players.end()) players[0] = PlayerDevices{true, 0};
    else std::swap(players[0], *first);
}

}  // namespace

Settings& Get() {
    static Settings s;
    return s;
}

namespace {
Settings g_defaults;
}

const Settings& Defaults() { return g_defaults; }

float Value(size_t i) {
    const Settings& s = Get();
    if (i < s.values.size()) return s.values[i];
    return i < kGame.values.size() ? kGame.values[i].def : 0.0f;
}

void ApplyKeys() {
    const Settings& s = Get();
    std::vector<input::KeyBind> binds;
    for (size_t i = 0; i < kGame.key_actions.size() && i < s.keys.size(); i++) {
        const input::KeyAction& a = kGame.key_actions[i];
        for (uint16_t k : s.keys[i])
            if (k) binds.push_back({k, a.target, a.index});
    }
    input::SetKeys(binds);
}

namespace {
std::string GuestName() {
    // Eight random hex digits keep the shared tag within the 15-character limit.
    std::string tag = "Guest";
    auto bits = std::random_device{}();
    for (int i = 0; i < 8; ++i, bits >>= 4) tag += "0123456789ABCDEF"[bits & 15];
    return tag;
}

bool WriteSettings(const toml::table& t) {
    std::filesystem::path tmp = File();
    tmp += ".tmp";
    std::ofstream f(tmp);
    f << t << "\n";
    f.close();
    return f && MoveFileExW(tmp.c_str(), File().c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
}
} // namespace

void Load() {
    Settings& s = Get();
    s.keys.clear();
    for (const input::KeyAction& a : kGame.key_actions) s.keys.push_back({a.keys[0], a.keys[1]});
    s.values.clear();
    for (const GameValue& v : kGame.values) s.values.push_back(v.def);
    g_defaults = s;
    g_defaults.live_account.gamertag = GuestName();
    toml::table t;
    try {
        if (std::filesystem::exists(File())) t = toml::parse_file(File().string());
    } catch (...) {
        // Leave unreadable settings untouched and avoid signing in with unrelated defaults.
        s.live_account.enabled = false;
        ApplyKeys();
        return;
    }
    std::string mode = t["display_mode"].value_or(std::string(kModes[uint32_t(s.display_mode)]));
    for (uint32_t i = 0; i < 3; i++)
        if (mode == kModes[i]) s.display_mode = DisplayMode(i);
    s.width = t["width"].value_or(s.width);
    s.height = t["height"].value_or(s.height);
    s.render_percent = t["render_percent"].value_or(s.render_percent);
    s.aspect = std::min(t["aspect"].value_or(s.aspect), kAspect32x9);
    s.hud_width = std::min(t["hud_width"].value_or(s.hud_width), kHud16x9);
    s.team_panel = std::min(t["team_panel"].value_or(s.team_panel), kTeamJoined);
    s.fov = std::min(t["fov"].value_or(s.fov), 150u);
    s.fps_cap = t["fps_cap"].value_or(s.fps_cap);
    s.vsync = t["vsync"].value_or(s.vsync);
    s.hdr_output = t["hdr_output"].value_or(s.hdr_output);
    s.fps_counter = t["fps_counter"].value_or(s.fps_counter);
    s.hide_hud = t["hide_hud"].value_or(s.hide_hud);
    s.skip_intros = t["skip_intros"].value_or(s.skip_intros);
    s.pause_on_focus_loss = t["pause_on_focus_loss"].value_or(s.pause_on_focus_loss);
    s.developer_mode = t["developer_mode"].value_or(s.developer_mode);
    s.aniso = t["anisotropic_filtering"].value_or(s.aniso);
    s.smaa = t["smaa"].value_or(s.smaa);
    s.msaa = std::min(t["msaa"].value_or(s.msaa), 8u);
    s.ambient_occlusion = std::min(t["ambient_occlusion"].value_or(s.ambient_occlusion), 2u);
    s.ao_strength = std::clamp(t["ao_strength"].value_or(s.ao_strength), 25u, 200u);
    s.grass_distance = std::clamp(t["grass_distance"].value_or(s.grass_distance), 100u, 400u);
    s.persistent_bodies = t["persistent_bodies"].value_or(s.persistent_bodies);
    s.weapon_tuning = std::min(t["weapon_tuning"].value_or(s.weapon_tuning), 1u);
    if (s.persistent_bodies != kBodiesAll) s.persistent_bodies = std::min(s.persistent_bodies, 256u);
    s.mouse_x = std::clamp(t["mouse_x"].value_or(s.mouse_x), 0.1f, 10.0f);
    s.mouse_y = std::clamp(t["mouse_y"].value_or(s.mouse_y), 0.1f, 10.0f);
    s.invert_mouse_x = t["invert_mouse_x"].value_or(s.invert_mouse_x);
    s.invert_mouse_y = t["invert_mouse_y"].value_or(s.invert_mouse_y);
    s.aim_assist = t["aim_assist"].value_or(s.aim_assist);
    s.acquisition_icon = t["acquisition_icon"].value_or(s.acquisition_icon);
    s.auto_zoom = t["auto_zoom"].value_or(s.auto_zoom);
    s.zoom_sensitivity = t["zoom_sensitivity"].value_or(s.zoom_sensitivity);
    s.zoom_sensitivity_percent = std::clamp(t["zoom_sensitivity_percent"].value_or(s.zoom_sensitivity_percent), 10u, 100u);
    s.slow_walk_mode = std::min(t["slow_walk_mode"].value_or(s.slow_walk_mode), 1u);
    s.sprint_mode = std::min(t["sprint_mode"].value_or(s.sprint_mode), 1u);
    s.lean_mode = std::min(t["lean_mode"].value_or(s.lean_mode), 1u);
    s.aim_mode = std::min(t["aim_mode"].value_or(s.aim_mode), 1u);
    s.walk_speed_mode = std::min(t["walk_speed_mode"].value_or(s.walk_speed_mode), 1u);
    s.vibration = t["vibration"].value_or(s.vibration);
    s.pad_invert_x = t["pad_invert_x"].value_or(s.pad_invert_x);
    s.pad_invert_y = t["pad_invert_y"].value_or(s.pad_invert_y);
    LoadPlayers(t, s.players);
    if (const toml::table* keys = t["keys"].as_table()) {
        for (size_t i = 0; i < kGame.key_actions.size(); i++) {
            const toml::array* a = (*keys)[KeySlug(kGame.key_actions[i].name)].as_array();
            if (!a) continue;
            for (size_t j = 0; j < 2; j++) {
                int64_t k = j < a->size() ? (*a)[j].value_or(int64_t(0)) : 0;
                s.keys[i][j] = k > 0 && k < input::kKeyCount ? uint16_t(k) : 0;
            }
        }
    }
    s.custom_textures = t["custom_textures"].value_or(s.custom_textures);
    s.dump_textures = t["dump_textures"].value_or(s.dump_textures);
    s.flicker_log = t["flicker_log"].value_or(s.flicker_log);
    s.texture_dump_format = std::min(t["texture_dump_format"].value_or(s.texture_dump_format), 1u);
    auto account = t["xbox_live"];
    s.live_direct = account["direct"].value_or(true);
    s.live_upnp = account["upnp"].value_or(s.live_upnp);
    s.live_offline = account["appear_offline"].value_or(false);
    s.live_account.enabled = account["enabled"].value_or(s.live_account.enabled);
    s.live_account.server = account["server"].value_or(s.live_account.server);
    s.live_account.gamertag = account["gamertag"].value_or(s.live_account.gamertag);
    // Older named accounts predate the guest switch. Keep their saved login.
    s.live_account.guest = account["guest"].value_or(s.live_account.gamertag.empty());
    if (s.live_account.guest && s.live_account.gamertag.empty()) {
        s.live_account.gamertag = g_defaults.live_account.gamertag;
        // Persist only the Live identity on first boot, preserving other settings.
        if (!account) t.insert("xbox_live", toml::table{});
        if (auto live = t["xbox_live"].as_table()) {
            live->insert_or_assign("gamertag", s.live_account.gamertag);
            live->insert_or_assign("guest", true);
            live->insert("enabled", s.live_account.enabled);
            live->insert("server", s.live_account.server);
            live->insert("direct", s.live_direct);
            live->insert("upnp", s.live_upnp);
            if (!WriteSettings(t)) LOGR("Live: could not save the generated guest name");
        }
    }
    s.join_ip = t["join_ip"].value_or(s.join_ip);
    s.audio_output = std::min(t["audio_output"].value_or(s.audio_output), audio::kOutputMono);
    for (size_t i = 0; i < kGame.values.size() && i < s.values.size(); i++) {
        const GameValue& v = kGame.values[i];
        if (v.toggle) s.values[i] = t[v.key].value_or(v.def > 0.5f) ? 1.0f : 0.0f;
        else s.values[i] = std::clamp(float(t[v.key].value_or(double(v.def))), v.lo, v.hi);
    }
    for (const Option& o : kGame.options) {
        if (o.flag) *o.flag = t[o.key].value_or(*o.flag);
        else *o.value = t[o.key].value_or(*o.value);
    }
    if (kGame.load) kGame.load(&t);
    audio::SetOutputMode(s.audio_output);
    ApplyKeys();
}

namespace {

toml::table Table() {
    const Settings& s = Get();
    toml::table t{{"display_mode", kModes[uint32_t(s.display_mode)]},
                  {"width", int64_t(s.width)},
                  {"height", int64_t(s.height)},
                  {"render_percent", int64_t(s.render_percent)},
                  {"aspect", int64_t(s.aspect)},
                  {"hud_width", int64_t(s.hud_width)},
                  {"team_panel", int64_t(s.team_panel)},
                  {"fov", int64_t(s.fov)},
                  {"fps_cap", int64_t(s.fps_cap)},
                  {"vsync", s.vsync},
                  {"hdr_output", s.hdr_output},
                  {"fps_counter", s.fps_counter},
                  {"hide_hud", s.hide_hud},
                  {"skip_intros", s.skip_intros},
                  {"pause_on_focus_loss", s.pause_on_focus_loss},
                  {"anisotropic_filtering", int64_t(s.aniso)},
                  {"smaa", s.smaa},
                  {"msaa", int64_t(s.msaa)},
                  {"ambient_occlusion", int64_t(s.ambient_occlusion)},
                  {"ao_strength", int64_t(s.ao_strength)},
                  {"grass_distance", int64_t(s.grass_distance)},
                  {"persistent_bodies", int64_t(s.persistent_bodies)},
                  {"weapon_tuning", int64_t(s.weapon_tuning)},
                  {"mouse_x", double(s.mouse_x)},
                  {"mouse_y", double(s.mouse_y)},
                  {"invert_mouse_x", s.invert_mouse_x},
                  {"invert_mouse_y", s.invert_mouse_y},
                  {"aim_assist", s.aim_assist},
                  {"acquisition_icon", s.acquisition_icon},
                  {"auto_zoom", s.auto_zoom},
                  {"zoom_sensitivity", s.zoom_sensitivity},
                  {"zoom_sensitivity_percent", int64_t(s.zoom_sensitivity_percent)},
                  {"slow_walk_mode", int64_t(s.slow_walk_mode)},
                  {"sprint_mode", int64_t(s.sprint_mode)},
                  {"lean_mode", int64_t(s.lean_mode)},
                  {"aim_mode", int64_t(s.aim_mode)},
                  {"walk_speed_mode", int64_t(s.walk_speed_mode)},
                  {"vibration", s.vibration},
                  {"pad_invert_x", s.pad_invert_x},
                  {"pad_invert_y", s.pad_invert_y},
                  {"custom_textures", s.custom_textures},
                  {"dump_textures", s.dump_textures},
                  {"flicker_log", s.flicker_log},
                  {"texture_dump_format", int64_t(s.texture_dump_format)},
                  {"join_ip", s.join_ip},
                  {"audio_output", int64_t(s.audio_output)}};
    for (const Option& o : kGame.options) {
        if (o.flag) t.insert(o.key, *o.flag);
        else t.insert(o.key, int64_t(*o.value));
    }
    for (size_t i = 0; i < kGame.values.size() && i < s.values.size(); i++) {
        if (kGame.values[i].toggle) t.insert(kGame.values[i].key, s.values[i] > 0.5f);
        else t.insert(kGame.values[i].key, double(s.values[i]));
    }
    for (int i = 0; i < kPlayers; i++) t.insert(PlayerKey(i), DevicesName(s.players[size_t(i)]));
    if (!kGame.key_actions.empty()) {
        toml::table keys;
        for (size_t i = 0; i < kGame.key_actions.size() && i < s.keys.size(); i++)
            keys.insert(KeySlug(kGame.key_actions[i].name), toml::array{int64_t(s.keys[i][0]), int64_t(s.keys[i][1])});
        t.insert("keys", std::move(keys));
    }
    if (s.developer_mode) t.insert("developer_mode", true);
    t.insert("xbox_live", toml::table{{"enabled", s.live_account.enabled},
                                     {"direct", s.live_direct},
                                     {"upnp", s.live_upnp},
                                     {"appear_offline", s.live_offline},
                                     {"guest", s.live_account.guest},
                                     {"server", s.live_account.server},
                                     {"gamertag", s.live_account.gamertag}});
    if (kGame.save) kGame.save(&t);
    return t;
}

}  // namespace

// written beside the real file and renamed over it, so a crash mid save keeps the old settings
void Save() {
    toml::table t = Table();
    // settings another game sharing this file keeps (SharedDir: one settings.toml for a launcher's games), and any
    // this game does not know, are kept as they are
    try {
        toml::table old = toml::parse_file(File().string());
        for (auto&& [key, node] : old)
            if (!t.contains(key.str())) node.visit([&](auto&& v) { t.insert(key, v); });
    } catch (...) {
    }
    if (!WriteSettings(t)) LOGR("Could not save settings");
}

void LogSettings() {
    std::ostringstream text;
    auto settings = Table();
    settings.erase("xbox_live");
    text << settings;
    std::istringstream lines(text.str());
    LOGR("Settings:");
    for (std::string line; std::getline(lines, line);)
        if (!line.empty()) LOGR("  %s", line.c_str());
}

Mode Desktop() {
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    DEVMODEW dm{};
    dm.dmSize = sizeof(dm);
    if (GetMonitorInfoW(mon, &mi) && EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &dm))
        return {dm.dmPelsWidth, dm.dmPelsHeight};
    return {uint32_t(GetSystemMetrics(SM_CXSCREEN)), uint32_t(GetSystemMetrics(SM_CYSCREEN))};
}

Mode Output() {
    const Settings& s = Get();
    if (s.width && s.height) return {s.width, s.height};
    return Desktop();
}

// Output for every frame: the desktop mode lookup reads the registry, so it runs again only when the resolution
// setting or the window's monitor changes
Mode CachedOutput() {
    struct Key {
        uint32_t width;
        uint32_t height;
        HMONITOR monitor;
        bool operator==(const Key&) const = default;
    };
    static std::mutex lock;
    static Key key{};
    static Mode mode{};
    const Settings& s = Get();
    Key now{s.width, s.height, MonitorFromWindow(static_cast<HWND>(Window()), MONITOR_DEFAULTTOPRIMARY)};
    std::lock_guard<std::mutex> guard(lock);
    if (!(now == key) || !mode.height) {
        key = now;
        mode = Output();
    }
    return mode;
}

// asked per frame and per HUD quad: CachedOutput costs a monitor lookup, the registry only on a change
bool Widescreen() {
    uint32_t aspect = Get().aspect;
    if (aspect == kAspect4x3) return false;
    if (aspect != kAspectAuto) return true;
    Mode m = CachedOutput();
    return m.width * 2 >= m.height * 3;  // 3:2 or wider
}

float WideAspect() {
    switch (Get().aspect) {
        case kAspect16x10: return 16.0f / 10.0f;
        case kAspect21x9: return 64.0f / 27.0f;  // the 2560 x 1080 panels' shape (3440 x 1440 is 43:18, a hair wider)
        case kAspect32x9: return 32.0f / 9.0f;
        case kAspectAuto: {
            Mode m = CachedOutput();
            return m.height ? std::clamp(float(m.width) / float(m.height), 4.0f / 3.0f, 32.0f / 9.0f) : 16.0f / 9.0f;
        }
        default: return 16.0f / 9.0f;
    }
}

float Narrow() { return (4.0f / 3.0f) / WideAspect(); }

float HudExtent() {
    if (Get().hud_width != kHud16x9) return 1.0f;
    return std::min(1.0f, (16.0f / 9.0f) / WideAspect());
}

float FovScale() {
    uint32_t fov = Get().fov;
    if (!fov || kGame.fov <= 0) return 1.0f;
    constexpr float kHalfDegree = 3.14159265f / 360.0f;
    return std::tan(float(fov) * kHalfDegree) / std::tan(kGame.fov * kHalfDegree);
}

float RenderScale(uint32_t guest_height) {
    float h = CachedOutput().height * (Get().render_percent / 100.0f);
    return guest_height ? std::max(h / guest_height, 0.1f) : 1.0f;
}


namespace {
std::atomic<bool> g_hdr_display{false};
}  // namespace
void SetHdrDisplay(bool on) { g_hdr_display = on; }
bool HdrDisplay() { return g_hdr_display; }

}  // namespace app
