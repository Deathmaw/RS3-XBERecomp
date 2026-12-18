// Movement speeds from the keyboard (2026-12-06). The movement keys are game actions (game_info.cpp key_actions,
// PadTarget::Game) and set the left stick themselves here; mouse.cpp sets the pawn's walking speeds each update.
//
// How the game moves (measured in training 2026-12-06, the pawn's and controller's variables by name):
// - the stick per axis: under m_fDeadZone 0.40 (xboxdynamic.umd) an axis is 0; past it aForward / aStrafe grow from 0
// - the pawn's GroundSpeed caps its Velocity (always equal while moving). Walking, the game sets it each frame to
//   m_fWalkingSpeed (250; crouched m_fCrouchedWalkingSpeed 125) times a step of the stick: 0.45 x0.5, 0.50 x0.6,
//   0.55-0.60 x0.7, 0.65-0.70 x0.8, 0.75-0.80 x0.9, 0.85-0.90 x1.0
// - past a run threshold the controller's bRun (+0x308 bit 0) comes on and GroundSpeed is m_fRunningSpeed (400;
//   crouched 250). A diagonal reaches it far sooner (0.525 per axis standing, 0.55 crouched), so a diagonal walked at
//   150 at most and diagonal keys at the straight levels ran (the user)
// So the keys walk at the lowest step on every heading (0.45 straight, 0.44 per axis diagonal: x0.5 both ways, far
// from the run threshold) and the walking speeds are set to twice the speed wanted (WalkScale): the same speed
// straight and diagonal, crouched in proportion. Run is the full stick, the game's own run.
// The user's choice: W A S D walk 250, Shift runs (400), Space the slowest walk (125).
#include <algorithm>
#include <atomic>
#include <chrono>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"

namespace {

enum MoveAction : uint8_t { kForward, kBack, kLeft, kRight, kRun, kSlowest, kPeekLeft, kPeekRight };
constexpr uint16_t kDpadLeft = 1u << 2, kDpadRight = 1u << 3;  // the controller's peek buttons
constexpr float kLowestStep = 0.45f, kLowestStepDiagonal = 0.44f;  // both x0.5 of the walking speed
constexpr float kWalkSpeed = 250, kSlowestSpeed = 125;             // standing; crouched in proportion (125, 62.5)
// Advanced walking speed (Settings::walk_speed_mode 1; user, 2026-12-11): the scroll wheel steps W A S D through the
// game's own stick steps, slowest to walk; Shift still runs, Space still the slowest. Beside a door the wheel works the
// door instead (its D-pad binds, game_info.cpp), and the step stays. Each step's stick a thumb would hold (sway.cpp)
constexpr float kSteps[] = {125, 150, 175, 200, 225, 250};
constexpr float kStepStick[] = {0.45f, 0.50f, 0.575f, 0.675f, 0.775f, 0.85f};
constexpr int kTopStep = 5;
int g_step = kTopStep;
std::atomic<bool> g_near_door{false};
std::atomic<bool> g_network_client{false};
std::atomic<bool> g_diagonal_ready{false}, g_diagonal_walk{false};

float g_scale = 1;  // the game's walking speeds times this: 1 the game's own (no keys moving)
float g_stick_x = 0, g_stick_y = 0;  // where the keys point a thumb's stick, for the weapon's lean (sway.cpp)
float g_aim_want = 0, g_aim_sent = 0;  // the crosshair: the stick a thumb would hold for this speed, the one sent
float g_aim_share = -1;  // the crosshair: the walking speed's share from the slowest (0) to 250 (1); -1 the stick's own

}  // namespace

// mouse.cpp: a door beside the pawn
void NearDoor(bool near) { g_near_door = near; }
// mouse.cpp: a game menu has the input (its D-pad steps the menu)
std::atomic<bool> g_in_menu{true};
void InGameMenu(bool menu) { g_in_menu = menu; }

// mouse.cpp: the walking speeds' scale now (1 when the keys move nothing or run)
float WalkScale() { return g_scale; }

void SetNetworkClient(bool client, bool diagonal_ready) {
    g_network_client = client;
    g_diagonal_ready = client && diagonal_ready;
}

bool KeyboardDiagonalWalk() { return g_diagonal_walk; }

// sway.cpp: where a thumb would hold the stick for this speed (walk 0.85, the slowest 0.5, run 1; a diagonal's
// length the same), for the weapon's lean only
void KeyStick(float& strafe, float& move) {
    strafe = g_stick_x;
    move = g_stick_y;
}

// sway.cpp: the crosshair's size follows the stick's strength, not the speed. The keys walk at the lowest step on
// every speed, so the stick a thumb would hold for the speed (Space 0.45, walk 0.85) and the stick's length the keys
// send (0.45, a diagonal 0.44 per axis); false when the keys walk nothing or run (the game's own then)
// sway.cpp: the crosshair evenly between the slowest walk's and 250's for the speed. The game's own curve barely moves
// up to ~0.82 stick and then steeply (user: steps 125-225 looked alike, 250 changed it)
float KeyAimShare() { return g_aim_share; }

bool KeyAim(float& want, float& sent) {
    want = g_aim_want;
    sent = g_aim_sent;
    return want > 0 && sent > 0;
}

// Leaning (Q / E, game actions kPeekLeft / kPeekRight). In play every press is handed to mouse.cpp
// (TakePeekStarted), which runs it (2026-12-07): standing, the game's own lean, a tap of the controller's D-pad side
// asked for here (TapPeek; only the game's lean plays the standing lean animation, the view's shift: measured), its
// ease sped to one pace and a switch made of two; moving, the lean is run there itself (the game takes no lean press
// while the stick moves). Outside play the keys hold the D-pad side. A D-pad side held past a switch made the game end
// the lean (measured), so in play the D-pad is only tapped.
// An earlier try let go of the stick for a press while moving: the pawn stopped, a stutter, the crosshair's spread
// jolting.
// A lean pressed while running ends the run and leans, walking on (as AARoaS's from a sprint, the user's choice
// 2026-12-06): Run held stays a walk until let go and pressed again (a run then ends the lean, the game's); Run on
// Toggle switches off. Lean stays a toggle: a Hold mode was tried (2026-12-07) and felt wonky (the user)
int g_peek_started = 0;     // a lean pressed in play: -1 left, +1 right (x2 from a run), until mouse.cpp takes it
bool g_run_blocked = false;  // Run held since a lean ended the run: a walk
bool g_run_on = false, g_slow_on = false;  // Run and Slow Walk on Toggle: on
int g_hold_side = 0;         // Lean on Hold: the last lean key pressed, while held (-1 left, +1 right), else 0
int g_tap_side = 0;          // mouse.cpp's D-pad tap: its side, until g_tap_until
std::chrono::steady_clock::time_point g_tap_until;

bool LeanPlay();  // mouse.cpp: in play, the keys' lean run there
void NameEntryPad(int port, input::Pad& pad);  // name_entry.cpp

// mouse.cpp: the controller's D-pad side pressed for a moment (the game's lean toggles on a press)
void TapPeek(int side) {
    g_tap_side = side;
    g_tap_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(80);
}

// mouse.cpp: the keys move the pawn (a standing lean press would be refused by the game)
bool KeysMoving() { return g_stick_x != 0 || g_stick_y != 0; }

void PeekPress(input::Pad& p, bool moving, bool running) {
    static bool was[2] = {};
    bool held[2] = {input::ActionHeld(kPeekLeft), input::ActionHeld(kPeekRight)};
    bool play = LeanPlay();
    for (int i = 0; i < 2; i++) {
        if (held[i] && !was[i] && play) {
            if (running) {
                if (app::Get().sprint_mode == 1) g_run_on = false;
                else g_run_blocked = true;
            }
            g_peek_started = (i ? 1 : -1) * (running ? 2 : 1);
            g_hold_side = i ? 1 : -1;
        } else if (!held[i] && was[i] && g_hold_side == (i ? 1 : -1)) {
            g_hold_side = 0;  // the last key pressed let go: the middle, even with the other key still held
        }
        was[i] = held[i];
    }
    if (play) {
        if (g_tap_side && std::chrono::steady_clock::now() < g_tap_until)
            p.buttons |= g_tap_side > 0 ? kDpadRight : kDpadLeft;
        return;
    }
    if (held[0]) p.buttons |= kDpadLeft;
    if (held[1]) p.buttons |= kDpadRight;
}

// mouse.cpp: Lean on Hold, the side wanted: the last lean key pressed while it is held, else 0 (the user, 2026-12-07:
// no switch on Hold; holding E then Q the lean goes to the middle and on left only while Q is held)
int HoldSide() { return g_hold_side; }

// mouse.cpp: a lean pressed in play, taken once (its side; x2 when it ended a run)
int TakePeekStarted() {
    int side = g_peek_started;
    g_peek_started = 0;
    return side;
}

// Slow Walk and Run, Hold or Toggle (2026-12-07, the overlay's Mouse and Keyboard > Movement, as AARoaS's;
// app::Settings slow_walk_mode, sprint_mode; defaults both held, game_info.cpp). On Toggle a press switches it on and
// off, either one on ends the other, and a toggled run ends when the keys stop moving. Held, Run wins over Slow Walk
void MoveModes(bool moving, bool& run, bool& slowest) {
    const app::Settings& s = app::Get();
    static bool was_slow = false, was_run = false, was_moving = false;
    bool slow_key = input::ActionHeld(kSlowest), run_key = input::ActionHeld(kRun);
    if (s.slow_walk_mode == 1) {
        if (slow_key && !was_slow) {
            g_slow_on = !g_slow_on;
            if (g_slow_on) g_run_on = false;
        }
    } else {
        g_slow_on = false;
    }
    if (s.sprint_mode == 1) {
        if (run_key && !was_run) {
            g_run_on = !g_run_on;
            if (g_run_on) g_slow_on = false;
        }
        if (was_moving && !moving) g_run_on = false;
    } else {
        g_run_on = false;
    }
    if (!run_key) g_run_blocked = false;
    was_slow = slow_key;
    was_run = run_key;
    was_moving = moving;
    run = s.sprint_mode == 1 ? g_run_on : run_key && !g_run_blocked;
    slowest = s.slow_walk_mode == 1 ? g_slow_on : slow_key;
}

void FireModePad(input::Pad& p);  // firemode.cpp
void ReloadPad(input::Pad& p);    // inventory.cpp
void SlotPad(input::Pad& p);      // inventory.cpp
void CommandPad(input::Pad& p);   // inventory.cpp
void MainMenuQuitPad(int port, input::Pad& p);  // menus.cpp
bool InventoryShown();             // inventory.cpp
bool SlotPicking();                // inventory.cpp

void MovementPad(int port, input::Pad& p) {
    MainMenuQuitPad(port, p);  // menus.cpp: X on the main menu quits (any port: the controller too)
    if (input::KeyboardPort() < 0) g_diagonal_walk = false;
    if (port != input::KeyboardPort()) return;
    g_diagonal_walk = false;
    // Black Arrow works a door with the D-pad's up and down anywhere in its wide door area, not only with the prompt up
    // as Rainbow Six 3 (user, 2026-12-12: slowing down with the wheel past a half-open door closed it on him). From the
    // keyboard and mouse, in play, those presses reach the game only beside a door with its prompt (mouse.cpp NearDoor);
    // a wheel's pick (the inventory, the command menu, a slot key) and the controller keep theirs
    if (!g_in_menu && !g_near_door && !input::UsingPad() && !InventoryShown() && !input::RadialMenuHeld() &&
        !SlotPicking())
        p.buttons &= uint16_t(~3u);
    FireModePad(p);  // firemode.cpp: Single cuts the mouse's trigger pull short
    ReloadPad(p);    // inventory.cpp: R a short X press only (a reload), never the wheel
    SlotPad(p);      // inventory.cpp: keys 1-4 pick the wheel's slots
    CommandPad(p);   // inventory.cpp: right click toggles Clear in the command menu
    NameEntryPad(port, p);  // name_entry.cpp: the cursor points the name wheel's stick
    int y = int(input::ActionHeld(kForward)) - int(input::ActionHeld(kBack));
    int x = int(input::ActionHeld(kRight)) - int(input::ActionHeld(kLeft));
    g_scale = 1;
    g_stick_x = g_stick_y = 0;
    g_aim_want = g_aim_sent = 0;
    g_aim_share = -1;
    // the wheel's notches step the walking speed (Advanced; not beside a door, where they work it)
    int notches = input::TakePlayNotches();
    bool advanced = app::Get().walk_speed_mode == 1;
    if (notches && advanced && !g_near_door) {
        int was = g_step;
        g_step = std::clamp(g_step + notches, 0, kTopStep);
        if (g_step != was) LOGR("rs3ba: walking speed %.0f", kSteps[g_step]);
    }
    float walk = advanced ? kSteps[g_step] : kWalkSpeed, walk_stick = advanced ? kStepStick[g_step] : 0.85f;
    bool run = false, slowest = false;
    MoveModes(x || y, run, slowest);
    PeekPress(p, x || y, run && (x || y));
    if (app::Get().sprint_mode == 1 ? !g_run_on : g_run_blocked) run = false;  // a lean just ended the run
    if (!x && !y) return;  // a controller's stick as it is
    float thumb = run ? 1.0f : slowest ? 0.5f : walk_stick;
    if (x && y) thumb *= 0.70710678f;
    g_stick_x = float(x) * thumb;
    g_stick_y = float(y) * thumb;
    float level = 1.0f;    // run: the full stick
    if (!run && g_network_client) {
        // The host simulates the received stick without our local speed multiplier.
        level = slowest ? kLowestStep : walk_stick;
        if (x && y) {
            if (!g_diagonal_ready || level == kLowestStep) level = kLowestStepDiagonal;
            else g_diagonal_walk = true;
        }
    } else if (!run) {
        level = x && y ? kLowestStepDiagonal : kLowestStep;
        // the lowest step is half the walking speed (250 standing)
        g_scale = (slowest ? kSlowestSpeed : walk) / (250.0f * 0.5f);
        // a thumb: 0.45 walks x0.5 (125), 0.85 x1.0 (250)
        g_aim_want = slowest ? 0.45f : walk_stick;
        g_aim_share = slowest ? 0.0f : (walk - kSlowestSpeed) / (kWalkSpeed - kSlowestSpeed);
        // the game's strength is per axis, not the length (measured: a diagonal 124, straight 127)
        g_aim_sent = x && y ? kLowestStepDiagonal : kLowestStep;
    }
    int16_t v = int16_t(32767.0f * level);
    if (x) p.lx = int16_t(x > 0 ? v : -v);
    if (y) p.ly = int16_t(y > 0 ? v : -v);
}
