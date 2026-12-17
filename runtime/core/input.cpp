// controllers through SDL: Xbox, PlayStation and Switch pads read into the console controller's report
#include "core/input.h"

#include <algorithm>
#include <iterator>
#include <mutex>
#include <utility>

#include <SDL3/SDL.h>

#include "app/app.h"
#include "core/log.h"

namespace input {

void MergeKeyboard(int port, Pad& p);  // keyboard.cpp

namespace {

// a controller takes the lowest free port when it is plugged in and keeps it until it is unplugged
std::mutex g_lock;
bool g_sdl = false;
SDL_Gamepad* g_pads[4] = {};

void AddPad(SDL_JoystickID id) {
    for (SDL_Gamepad* pad : g_pads)
        if (pad && SDL_GetGamepadID(pad) == id) return;
    SDL_Gamepad** slot = std::find(std::begin(g_pads), std::end(g_pads), nullptr);
    if (slot == std::end(g_pads)) return;
    *slot = SDL_OpenGamepad(id);
    const char* name = *slot ? SDL_GetGamepadName(*slot) : SDL_GetError();
    LOGI("input: controller %d %s: %s", int(slot - g_pads) + 1, *slot ? "plugged in" : "failed to open", name ? name : "");
}

void RemovePad(SDL_JoystickID id) {
    for (int i = 0; i < 4; i++) {
        if (!g_pads[i] || SDL_GetGamepadID(g_pads[i]) != id) continue;
        SDL_CloseGamepad(g_pads[i]);
        g_pads[i] = nullptr;
        LOGI("input: controller %d unplugged", i + 1);
    }
}

// once a millisecond at most, however many ports and threads read
void UpdatePads() {
    static uint64_t last = 0;
    uint64_t now = SDL_GetTicks();
    if (!g_sdl || now == last) return;
    last = now;
    SDL_PumpEvents();
    SDL_Event e;
    while (SDL_PeepEvents(&e, 1, SDL_GETEVENT, SDL_EVENT_FIRST, SDL_EVENT_LAST) == 1) {
        if (e.type == SDL_EVENT_GAMEPAD_ADDED) AddPad(e.gdevice.which);
        else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) RemovePad(e.gdevice.which);
    }
}

}  // namespace

void Init() {
    if (g_sdl) return;  // started already for the game code window
    // WGI reads the triggers apart and HIDAPI takes PlayStation and Switch pads. Reads come from the guest's threads,
    // so SDL's own thread takes the device notices.
    SDL_SetHint(SDL_HINT_JOYSTICK_THREAD, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_WGI, "1");
    SDL_SetHint(SDL_HINT_JOYSTICK_RAWINPUT, "0");
    SDL_SetHint(SDL_HINT_XINPUT_ENABLED, "0");
    SDL_SetHint(SDL_HINT_JOYSTICK_DIRECTINPUT, "0");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        LOGE("input: SDL failed to start, no controllers: %s", SDL_GetError());
        return;
    }
    int v = SDL_GetVersion();
    LOGI("input: SDL %d.%d.%d", SDL_VERSIONNUM_MAJOR(v), SDL_VERSIONNUM_MINOR(v), SDL_VERSIONNUM_MICRO(v));
    std::lock_guard lock(g_lock);
    g_sdl = true;
    int count = 0;
    if (SDL_JoystickID* ids = SDL_GetGamepads(&count)) {
        for (int i = 0; i < count; i++) AddPad(ids[i]);
        SDL_free(ids);
    }
}

namespace {

// the controller in slot as the console's report, nothing when the slot is empty (g_lock held)
// note: the controller counts as the one in use (UsingPad: icons, the keyboard port's rumble) when used
Pad ReadSlot(int slot, bool note) {
    Pad p;
    {
        if (SDL_Gamepad* pad = slot >= 0 && slot < 4 ? g_pads[slot] : nullptr) {
            p.connected = true;
            constexpr SDL_GamepadButton kButtons[] = {
                SDL_GAMEPAD_BUTTON_DPAD_UP,   SDL_GAMEPAD_BUTTON_DPAD_DOWN,  SDL_GAMEPAD_BUTTON_DPAD_LEFT,
                SDL_GAMEPAD_BUTTON_DPAD_RIGHT, SDL_GAMEPAD_BUTTON_START,     SDL_GAMEPAD_BUTTON_BACK,
                SDL_GAMEPAD_BUTTON_LEFT_STICK, SDL_GAMEPAD_BUTTON_RIGHT_STICK};
            for (int i = 0; i < 8; i++) p.buttons |= uint16_t(SDL_GetGamepadButton(pad, kButtons[i]) << i);
            // A B X Y black white
            constexpr SDL_GamepadButton kAnalog[] = {SDL_GAMEPAD_BUTTON_SOUTH, SDL_GAMEPAD_BUTTON_EAST,
                                                     SDL_GAMEPAD_BUTTON_WEST,  SDL_GAMEPAD_BUTTON_NORTH,
                                                     SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER};
            for (int i = 0; i < 6; i++) p.analog[i] = SDL_GetGamepadButton(pad, kAnalog[i]) ? 0xFF : 0;
            auto axis = [&](SDL_GamepadAxis a) { return int(SDL_GetGamepadAxis(pad, a)); };
            // 0 to 32767 into 0 to 255
            p.analog[6] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_LEFT_TRIGGER), 0) >> 7);
            p.analog[7] = uint8_t(std::max(axis(SDL_GAMEPAD_AXIS_RIGHT_TRIGGER), 0) >> 7);
            // SDL's sticks have y down
            // not plain negation: -32768 has no positive
            p.lx = int16_t(axis(SDL_GAMEPAD_AXIS_LEFTX));
            p.ly = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_LEFTY));
            p.rx = int16_t(axis(SDL_GAMEPAD_AXIS_RIGHTX));
            p.ry = int16_t(-1 - axis(SDL_GAMEPAD_AXIS_RIGHTY));
            // the controller used (a button, a trigger, a stick well off centre): its icons
            bool used = p.buttons != 0;
            for (uint8_t a : p.analog) used = used || a > 30;
            for (int16_t s : {p.lx, p.ly, p.rx, p.ry}) used = used || s > 12000 || s < -12000;
            if (used && note) NoteInput(true);
            // the overlay's Controller tab: the look stick inverted
            if (app::Get().pad_invert_x) p.rx = int16_t(-1 - p.rx);
            if (app::Get().pad_invert_y) p.ry = int16_t(-1 - p.ry);
        }
    }
    return p;
}

app::PlayerDevices DevicesOf(int port) {
    return port >= 0 && port < app::kPlayers ? app::Get().players[size_t(port)] : app::PlayerDevices{};
}

}  // namespace

int KeyboardPort() {
    for (int i = 0; i < app::kPlayers; i++)
        if (app::Get().players[size_t(i)].keyboard) return i;
    return -1;
}

bool SlotPlugged(int slot) {
    std::lock_guard lock(g_lock);
    UpdatePads();
    return slot >= 0 && slot < 4 && g_pads[slot];
}

std::string SlotName(int slot) {
    std::lock_guard lock(g_lock);
    const char* name = slot >= 0 && slot < 4 && g_pads[slot] ? SDL_GetGamepadName(g_pads[slot]) : nullptr;
    return name ? name : "";
}

// the port's devices (Settings::players, the overlay's Input Devices): its controller slot's report, and the keyboard
// and mouse merged in when they are its
Pad Poll(int port) {
    app::PlayerDevices dev = DevicesOf(port);
    Pad p;
    {
        std::lock_guard lock(g_lock);
        UpdatePads();
        // only the keyboard's own port's controller (or any, with the keyboard on none) switches between the keyboard's
        // and the controller's icons: another player's controller left them flickering in split screen
        int keys = KeyboardPort();
        p = ReadSlot(dev.pad, keys < 0 || keys == port);
    }
    MergeKeyboard(port, p);  // only on the keyboard's port (KeyboardPort)
    if (app::kGame.pad) app::kGame.pad(port, p);
    // the settings overlay has the controller: the game sees it still plugged in, nothing pressed
    if (app::MenuOpen()) {
        Pad idle;
        idle.connected = p.connected;
        return idle;
    }
    return p;
}

uint16_t HeldOnAnyController() {
    constexpr std::pair<SDL_GamepadButton, uint16_t> kFaceButtons[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, 0x1000}, {SDL_GAMEPAD_BUTTON_EAST, 0x2000},
        {SDL_GAMEPAD_BUTTON_WEST, 0x4000},  {SDL_GAMEPAD_BUTTON_NORTH, 0x8000}};
    std::lock_guard lock(g_lock);
    UpdatePads();
    uint16_t held = 0;
    for (SDL_Gamepad* pad : g_pads)
        for (auto [button, mask] : kFaceButtons)
            if (pad && SDL_GetGamepadButton(pad, button)) held |= mask;
    return held;
}

void StopRumble() {
    std::lock_guard lock(g_lock);
    for (SDL_Gamepad* pad : g_pads)
        if (pad) SDL_RumbleGamepad(pad, 0, 0, 0);
}

void StopPortRumble(int port) {
    app::PlayerDevices dev = DevicesOf(port);
    std::lock_guard lock(g_lock);
    if (dev.pad >= 0 && dev.pad < 4 && g_pads[dev.pad]) SDL_RumbleGamepad(g_pads[dev.pad], 0, 0, 0);
}

// the motors run until set again: the port's own controller (its slot in Settings::players)
void Rumble(int port, uint16_t left, uint16_t right) {
    if (app::kGame.rumble) app::kGame.rumble(port, left, right);
    app::PlayerDevices dev = DevicesOf(port);
    // off with the setting, and on the keyboard's port while the keyboard and mouse are in use (a controller left on
    // the desk stays still); the other players' controllers rumble on
    if (!app::Get().vibration || (dev.keyboard && !UsingPad())) left = right = 0;
    std::lock_guard lock(g_lock);
    if (dev.pad >= 0 && dev.pad < 4 && g_pads[dev.pad]) SDL_RumbleGamepad(g_pads[dev.pad], left, right, 0);
}

}  // namespace input
