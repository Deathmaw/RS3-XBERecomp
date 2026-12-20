// Mouse look for Rainbow Six 3 (2026-12-06), after AARoaS's (optional\mouse.cpp): the mouse's raw counts turn the
// player controller's Rotation directly, as a PC game turns its camera; keys and mouse buttons press the controller
// (game_info.cpp key_actions).
//
// UXboxViewport::UpdateInput is 0x1A5260 here (RS3 0x16CC20, the same vtable slot) (thiscall (reset, delta time), ret 8; it reads the controllers through
// XInputGetState at 0x16CD0C). Viewport +0x18 is its client, client +0x30 the viewports (the first the player's), a
// viewport's +0x34 its actor (UPlayer::Actor, the PlayerController): the same as AARoaS.
//
// Variables are found through Unreal's reflection by name (AARoaS's aim_assist.cpp way, measured 2026-12-06 for this
// build): a name entry is its index, flags, hash next, one byte, then the text (the index 13 bytes before the text;
// a name keeps the spelling it was first made with, so the text is compared without case); an object has its name
// index at +0x20 and class at +0x24; a class its super at +0x2C and first field at +0x38, fields chained at +0x30; a
// property its byte offset at +0x4C (Actor.Location +0x19C, Actor.Rotation +0x1A8: Pitch, Yaw, Roll in 65536ths of
// a turn).
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <cstdio>
#include <string>
#include <unordered_map>
#include <vector>


#include "app/app.h"
#include "live.h"
#include "xdk/live_relay.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/screen2d.h"
#include "gpu/texturedumper.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

namespace {

constexpr uint32_t kObjName = 0x20, kObjClass = 0x24, kSuper = 0x2C, kChildren = 0x38, kNext = 0x30;
constexpr uint32_t kPropertyOffset = 0x4C, kNameIndexBefore = 13;
constexpr uint32_t kClient = 0x18, kViewports = 0x30, kActor = 0x34;
constexpr float kUnitsPerCount = 4.0f;  // Rotation units a count at sensitivity 1: 0.022 degrees, as common PC games

bool Readable(uint32_t a, uint32_t n) { return a >= 0x10000 && mem::IsCommitted(a) && mem::IsCommitted(a + n - 1); }

// the indexes a name may have: each place its whole text sits in memory, any case. The same text can sit elsewhere,
// so the caller keeps the one a class has.
// A scan of all memory takes ~30 ms; one per name stalled the game ~1 s at a mission's start (36 names) and 106 ms at
// the inventory wheel's first opening (perf log, 2026-12-13). So a scan looks for every name the hooks use (kKnown)
// not looked for yet, at once, by their first two letters
const char* const kKnown[] = {
    "GameReplicationInfo", "TeamID", "m_aTeamScore", "m_strGameResultMsg",
    "PlayerReplicationInfo", "m_iRoundsWon", "Rotation", "Level", "Pauser", "Pawn", "ViewTarget", "FovAngle", "DefaultFOV", "m_CurrentCircumstantialAction",
    "m_Door", "aQueryTarget", "bHasAction", "bInRange",
    "m_fWalkingSpeed", "m_fCrouchedWalkingSpeed", "XLevel", "m_bIsDeadBody", "MovementAnims", "CollisionHeight",
    "CrouchHeight", "Velocity", "m_fPeeking", "m_bPeekRight", "m_bWantsToPeek", "m_bAim", "m_bPeekingTransition",
    "m_bPostureTransition", "m_bWeaponTransition", "m_bPawnSpecificAnimInProgress", "m_bChangingStance",
    "m_bPeekingLeft", "StandPeekRWalkFront", "StandPeekRWalkRight", "StandPeekLWalkFront", "StandPeekLWalkRight",
    "CrouchPeekRWalkFront", "CrouchPeekRWalkRight", "CrouchPeekLWalkFront", "CrouchPeekLWalkRight", "Physics", "bRun",
    "m_InteractionInventory", "m_fReloadTimer", "m_bShowMenu", "m_rRotationOffset",
    "aTurnJoystick", "aLookUpJoystick", "NetMode", "NetClientMaxTickRate", "HandleWalking"};

const std::vector<uint32_t>& NameIndexes(uint8_t* base, const char* text) {
    static std::unordered_map<std::string, std::vector<uint32_t>> cache;
    static std::unordered_map<std::string, std::chrono::steady_clock::time_point> retry_at;
    static std::vector<uint32_t> none;
    auto lower = [](const char* s) {
        std::string l(s);
        for (char& c : l) c = char(std::tolower(uint8_t(c)));
        return l;
    };
    std::string key = lower(text);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    auto wait = retry_at.find(key);
    if (wait != retry_at.end() && std::chrono::steady_clock::now() < wait->second) return none;
    // this one, and each known name never looked for
    std::vector<std::string> wanted{key};
    for (const char* k : kKnown) {
        std::string l = lower(k);
        if (l != key && !cache.count(l) && !retry_at.count(l)) wanted.push_back(l);
    }
    std::vector<std::vector<uint32_t>> found(wanted.size());
    static std::vector<std::vector<uint16_t>> by_start(0x10000);  // the first two letters (| 0x20) to wanted
    for (auto& v : by_start) v.clear();
    for (size_t w = 0; w < wanted.size(); w++)
        by_start[(uint8_t(wanted[w][0]) | 0x20) << 8 | (uint8_t(wanted[w][1]) | 0x20)].push_back(uint16_t(w));
    auto scan_start = std::chrono::steady_clock::now();
    for (uint32_t page = 0x10000; page < 0x80000000u; page += 0x1000) {
        if (!mem::IsCommitted(page) || !mem::IsCommitted(page - 0x1000)) continue;
        bool next = mem::IsCommitted(page + 0x1000);  // a text may run into the next page
        uint32_t end = next ? 0x1000 : 0x1000 - 2;
        const uint8_t* p = base + page;
        for (uint32_t i = 0; i < end; i++) {
            const auto& candidates = by_start[(p[i] | 0x20) << 8 | (p[i + 1] | 0x20)];
            for (uint16_t w : candidates) {
                size_t n = wanted[w].size() + 1;
                if (!next && i + n > 0x1000) continue;
                if (_strnicmp((const char*)p + i, wanted[w].c_str(), n) != 0) continue;
                // the byte before the text is the entry's own (not a word's end): it can be a letter (measured
                // 2026-12-07: 'c' before every pawn name in three runs, each dropped: no walk speeds, no lean while
                // moving). A text inside a longer word gives a wrong index, which no class has (Field)
                uint32_t index = X86_MEM32(page + i - kNameIndexBefore);
                // every place: a level's data can hold the same text many times, ahead of the name table's own
                // entry (kept to 12 once, the real one fell past them: no walk speeds, no lean while moving, measured)
                auto& out = found[w];
                if (index && index < 0x40000 && std::find(out.begin(), out.end(), index) == out.end() && out.size() < 4096)
                    out.push_back(index);
            }
        }
    }
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - scan_start).count();
    size_t got = 0;
    for (size_t w = 0; w < wanted.size(); w++) {
        if (found[w].empty()) {  // not loaded yet: asked again, at most each 2 s
            retry_at[wanted[w]] = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        } else {
            retry_at.erase(wanted[w]);
            cache[wanted[w]] = std::move(found[w]);
            got++;
        }
    }
    static int lines = 0;
    if (lines++ < 100) LOGR("names: one scan for %s and %zu others took %.1f ms, %zu found", text, wanted.size() - 1, ms, got);
    it = cache.find(key);
    return it != cache.end() ? it->second : none;
}

// the property named so in the object's class or its supers
uint32_t Field(uint8_t* base, uint32_t object, uint32_t name) {
    uint32_t cls = Readable(object, 0x40) ? X86_MEM32(object + kObjClass) : 0;
    for (int depth = 0; cls && depth < 32 && Readable(cls, 0x40); depth++, cls = X86_MEM32(cls + kSuper))
        for (uint32_t f = X86_MEM32(cls + kChildren), n = 0; f && n < 4096 && Readable(f, 0x60); f = X86_MEM32(f + kNext), n++)
            if (X86_MEM32(f + kObjName) == name) return f;
    return 0;
}

// a property's byte offset in the object, 0 when it has none of that name
uint32_t Offset(uint8_t* base, uint32_t object, const char* name) {
    for (uint32_t index : NameIndexes(base, name))
        if (uint32_t f = Field(base, object, index)) return X86_MEM32(f + kPropertyOffset);
    return 0;
}

// a bool property's byte offset and bit (Unreal packs bools into shared dwords): the bit mask is kept after the offset in
// the property, the first single-bit dword past it (its dwords logged once, to check)
bool BoolBit(uint8_t* base, uint32_t object, const char* name, uint32_t& offset, uint32_t& mask) {
    for (uint32_t index : NameIndexes(base, name))
        if (uint32_t f = Field(base, object, index)) {
            offset = X86_MEM32(f + kPropertyOffset);
            char dump[256];
            int n = 0;
            for (uint32_t at = 0x40; at < 0x80; at += 4) n += snprintf(dump + n, sizeof dump - n, " %08X", X86_MEM32(f + at));
            LOGR("rs3ba: bool %s: property +0x40..:%s", name, dump);
            for (uint32_t at = kPropertyOffset + 4; at < kPropertyOffset + 0x30; at += 4) {
                uint32_t v = X86_MEM32(f + at);
                if (v && !(v & (v - 1))) {
                    mask = v;
                    return true;
                }
            }
            return false;
        }
    return false;
}

// the controller's bRun (RS3: +0x308 bit 1, fixed there; Black Arrow 2026-12-12: by name, the controller's fields moved)
bool Running(uint8_t* base, uint32_t controller) {
    static uint32_t learned = 0, at = 0, mask = 0;
    if (controller != learned) {
        learned = controller;
        if (!BoolBit(base, controller, "bRun", at, mask)) at = mask = 0;
        LOGR("rs3ba: bRun +0x%X bit %X", at, mask);
    }
    return at && (X86_MEM32(controller + at) & mask);
}

// the name indexes of the lean's walk animations (R6Rainbow_UKX: Stand/CrouchPeek L/R WalkFront / WalkRight). A text
// can sit in memory outside the name table too (a stray index), and the real ones were made together as the animation
// package loaded: each name takes its candidate nearest the middle of all of them. Found once, logged
void PeekWalkNames(uint8_t* base, bool crouched, bool left, uint32_t& front, uint32_t& right) {
    static uint32_t found[8] = {};  // (crouched, left, right?) -> index
    static bool done = false;
    static std::chrono::steady_clock::time_point next;
    if (!done && std::chrono::steady_clock::now() >= next) {  // again each 2 s until all are found (one run: none)
        next = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        done = true;
        static const char* names[8] = {"StandPeekRWalkFront",  "StandPeekRWalkRight",  "StandPeekLWalkFront",
                                       "StandPeekLWalkRight",  "CrouchPeekRWalkFront", "CrouchPeekRWalkRight",
                                       "CrouchPeekLWalkFront", "CrouchPeekLWalkRight"};
        std::vector<uint32_t> all;
        for (const char* n : names)
            for (uint32_t i : NameIndexes(base, n)) all.push_back(i);
        std::sort(all.begin(), all.end());
        uint32_t mid = all.empty() ? 0 : all[all.size() / 2];
        for (int k = 0; k < 8; k++) {
            uint32_t best = 0;
            for (uint32_t i : NameIndexes(base, names[k]))
                if (!best || (i > mid ? i - mid : mid - i) < (best > mid ? best - mid : mid - best)) best = i;
            found[k] = best;
            if (!best) done = false;
            LOGR("peek: %s = %X (%zu candidates)", names[k], best, NameIndexes(base, names[k]).size());
        }
    }
    int k = (crouched ? 4 : 0) + (left ? 2 : 0);
    front = found[k];
    right = found[k + 1];
}

// one of the lean's walk animations (the game's own set when it chose one itself)
bool IsPeekWalkName(uint8_t* base, uint32_t index) {
    for (int k = 0; k < 4; k++) {
        uint32_t front = 0, right = 0;
        PeekWalkNames(base, k & 1, k & 2, front, right);
        if (index && (index == front || index == right)) return true;
    }
    return false;
}

// the controller's variables, looked up again for each new controller (each map has its own)
struct Controller {
    uint32_t object = 0;
    uint32_t net_mode = 0, client_rate = 0;
    uint32_t walking_fn = 0;
    bool diagonal = false;
    uint32_t rotation = 0, level = 0, pauser = 0, fov = 0, default_fov = 0, pawn = 0, view_target = 0;
    float wide_fov = 0;  // the widest DefaultFOV seen: the unzoomed angle
} g_pc;

// HandleWalking checks both axes against 0.5 before it checks the normal
// run threshold. Use the normal threshold for a keyboard diagonal only.
// Validate the loaded UFunction and both float operands before changing either.
bool DiagonalWalk(uint8_t* base, bool enable) {
    uint32_t fn = g_pc.walking_fn;
    if (!fn || !Readable(fn, 0x4C) || X86_MEM32(fn + 0x44) != 0x182) return false;
    uint32_t code = X86_MEM32(fn + 0x40);
    if (!Readable(code, 0x182)) return false;
    float expected = g_pc.diagonal ? 0.90f : 0.50f;
    for (uint32_t at : {0x83u, 0x94u}) {
        float value;
        std::memcpy(&value, base + code + at, sizeof value);
        if (X86_MEM8(code + at - 1) != 0x1E || value != expected) return false;
    }
    if (enable != g_pc.diagonal) {
        float threshold = enable ? 0.90f : 0.50f;
        for (uint32_t at : {0x83u, 0x94u})
            std::memcpy(base + code + at, &threshold, sizeof threshold);
        g_pc.diagonal = enable;
    }
    return true;
}

void Learn(uint8_t* base, uint32_t controller) {
    if (controller == g_pc.object) return;
    if (g_pc.diagonal) DiagonalWalk(base, false);
    g_pc = {};
    g_pc.object = controller;
    g_pc.rotation = Offset(base, controller, "Rotation");
    g_pc.level = Offset(base, controller, "Level");
    uint32_t level = g_pc.level ? X86_MEM32(controller + g_pc.level) : 0;
    if (Readable(level, 0x40)) g_pc.pauser = Offset(base, level, "Pauser");
    if (app::kGame.network_link && Readable(level, 0x40)) {
        g_pc.net_mode = Offset(base, level, "NetMode");
        g_pc.client_rate = Offset(base, controller, "NetClientMaxTickRate");
        for (auto name : NameIndexes(base, "HandleWalking"))
            if ((g_pc.walking_fn = Field(base, controller, name))) break;
    }
    g_pc.pawn = Offset(base, controller, "Pawn");
    g_pc.view_target = Offset(base, controller, "ViewTarget");
    g_pc.fov = Offset(base, controller, "FovAngle");
    g_pc.default_fov = Offset(base, controller, "DefaultFOV");
    LOGR("mouse: controller %08X: Rotation +0x%X, Level +0x%X, LevelInfo.Pauser +0x%X, FovAngle +0x%X, DefaultFOV +0x%X, Pawn +0x%X",
         controller, g_pc.rotation, g_pc.level, g_pc.pauser, g_pc.fov, g_pc.default_fov, g_pc.pawn);
}

bool Paused(uint8_t* base) {
    if (!g_pc.level || !g_pc.pauser) return false;
    uint32_t level = X86_MEM32(g_pc.object + g_pc.level);
    return Readable(level + g_pc.pauser, 4) && X86_MEM32(level + g_pc.pauser) != 0;
}

float g_rest_x = 0, g_rest_y = 0;  // fractions of a unit not written yet
bool g_lean_play = false;  // in play with the lean's fields found: the keys' lean is run here

// The title submits kills and deaths separately from its replicated
// scoreboard. The winner update can arrive after the stat write on a client.
struct RoundResult {
    uint64_t room = 0, generation = 0;
    std::chrono::steady_clock::time_point until{}, next{};
    std::future<live::MatchReply> pending;
    uint32_t submitted = 0;
    bool teamResult = false;
    // Team rounds use the result message and team score in GameReplicationInfo.
    // TeamID 2 (green) and 3 (red) correspond to score slots 0 and 1.
    bool TeamResult(uint8_t* base, uint32_t controller, uint32_t info) {
        auto at = Offset(base, controller, "GameReplicationInfo");
        if (!at || !Readable(controller, at + 4)) return false;
        auto game = X86_MEM32(controller + at);
        if (!game || !info) return false;
        auto message = Offset(base, game, "m_strGameResultMsg");
        auto score = Offset(base, game, "m_aTeamScore");
        auto team = Offset(base, info, "TeamID");
        if (!message || !score || !team || !Readable(game, message + 8) ||
            !Readable(game, score + 8) || !Readable(info, team + 4)) return false;
        auto result = X86_MEM32(game + message);
        auto length = X86_MEM32(game + message + 4);
        if (length < 2 || length > 64 || !Readable(result, 2 * length)) return false;
        auto matches = [&](const wchar_t* label) {
            return length == std::wcslen(label) + 1 && !std::memcmp(base + result, label, length * 2);
        };
        unsigned winner = matches(L"GreenTeamWonRound") ? 2 : matches(L"RedTeamWonRound") ? 3 : 0;
        if (!winner) return false;
        auto green = X86_MEM32(game + score), red = X86_MEM32(game + score + 4);
        teamResult = true;
        if (submitted || X86_MEM32(info + team) != winner || green > 10000 || red > 10000 ||
            !(winner == 2 ? green : red)) return true;
        uint32_t round = green + red;
        std::string body(reinterpret_cast<const char*>(&room), 8);
        body.append(reinterpret_cast<const char*>(&round), 4);
        pending = live::CommunityRequest(L"team-win", std::move(body));
        submitted = round;
        return true;
    }

    void Poll(uint8_t* base, uint32_t controller) {
        using namespace std::chrono;
        if (!room) return;
        auto now = steady_clock::now();
        if (now > until) { room = 0; return; }
        if (now < next) return;
        next = now + milliseconds(250);
        if (live::Current().generation != generation || xnet::LiveRoom() != room) {
            room = 0;
            return;
        }
        if (pending.valid()) {
            if (pending.wait_for(seconds(0)) != std::future_status::ready) return;
            auto result = pending.get();
            LOGR("Live statistics: %s %u, status %u", teamResult ? "team victory in round" : "rounds won",
                 submitted, result.status);
            if (result.status != 200) {
                submitted = 0;
                next = now + seconds(2);
                return;
            }
        }
        auto at = Offset(base, controller, "PlayerReplicationInfo");
        if (!at || !Readable(controller, at + 4)) return;
        auto info = X86_MEM32(controller + at);
        if (TeamResult(base, controller, info) || teamResult) return;
        auto offset = info ? Offset(base, info, "m_iRoundsWon") : 0;
        if (!offset || !Readable(info, offset + 4)) return;
        auto wins = X86_MEM32(info + offset);
        if (wins <= submitted || wins > 10000) return;
        std::string body(reinterpret_cast<const char*>(&room), 8);
        body.append(reinterpret_cast<const char*>(&wins), 4);
        pending = live::CommunityRequest(L"round-wins", std::move(body));
        submitted = wins;
    }
} roundResult;
}  // namespace

void blackarrow::WatchRoundResult() {
    roundResult = {};
    roundResult.room = xnet::LiveRoom();
    roundResult.generation = live::Current().generation;
    roundResult.until = std::chrono::steady_clock::now() + std::chrono::seconds(10);
}

// movement.cpp: the keys' lean presses come here (TakePeekStarted), not to the controller's D-pad
bool LeanPlay() { return g_lean_play; }

void MenusUpdate(X86Context& ctx, uint8_t* base, bool menu, uint32_t controller);  // menus.cpp
void SetShown43(bool shown);  // widescreen.cpp
bool MenuPageUp(uint8_t* base);  // menus.cpp
void KeyIconsFrame(bool menu);  // key_icons.cpp
void FireModeFrame();     // firemode.cpp
bool SlotPicking();       // inventory.cpp
void NearDoor(bool near);  // movement.cpp
void InGameMenu(bool menu);  // movement.cpp
void SlotWheel(uint32_t inventory, uint32_t show_at, uint32_t show_mask);  // inventory.cpp
void AddOverlayMakers();  // overlays.cpp
const char* ScopeGroup(bool wide, float aspect);
float WalkScale();  // movement.cpp
void SetNetworkClient(bool client, bool diagonal_ready);  // movement.cpp
bool KeyboardDiagonalWalk();
void SwayUpdate(bool play);  // sway.cpp
void SwayViewport(uint32_t viewport);
void SwayLook(int32_t yaw, int32_t pitch);
int TakePeekStarted();  // movement.cpp
int HoldSide();
void TapPeek(int side);
void FreeLookHeld(bool held);                 // freelook.cpp
bool FreeLookTurn(int32_t yaw, int32_t pitch);
bool KeysMoving();

// A controller's look: this function (UViewport input, the native stick code; Rainbow Six 3's sub_0016CC20) writes
// the stick's turn for this frame to aTurnJoystick / aLookUpJoystick (time-smoothed, m_fSmoothingTime 0.15 s), and
// R6PlayerController.UpdateRotation adds it to the view each frame with no DeltaTime (the script, xboxufiles.umd):
// made for the Xbox's 30 frames a second (Black Arrow's script the same, xboxdynamic.umd). At 200 the view turned ~7 times as fast and the ramp felt like a mouse
// (Rainbow Six 3, user, 2026-12-14; measured: full stick ~1100 units a frame at 30, the same a frame at 200; at a 30 fps cap the
// user found it slow and controllable). So both are scaled by the frame's time x 30, a second's turn as at 30; the
// script keeps whole units (int += float), so the fraction is carried to the next frame (small pushes kept)
void PadLookPerSecond(uint8_t* base, uint32_t controller, int view) {  // view: the split screen player (0-3)
    static uint32_t turn_at = 0, look_at = 0, learned = 0;
    if (!learned) {  // the field offsets, the same in every player's controller
        learned = controller;
        turn_at = Offset(base, controller, "aTurnJoystick");
        look_at = Offset(base, controller, "aLookUpJoystick");
        LOGR("mouse: stick look per second: aTurnJoystick +0x%X, aLookUpJoystick +0x%X", turn_at, look_at);
    }
    static std::chrono::steady_clock::time_point lasts[4] = {};
    auto& last = lasts[view & 3];
    auto now = std::chrono::steady_clock::now();
    float k = last.time_since_epoch().count() ? std::clamp(std::chrono::duration<float>(now - last).count() * 30.0f, 0.02f, 3.0f) : 1.0f;
    last = now;
    static float rests[4][2] = {};
    float* rest = rests[view & 3];
    uint32_t at[2] = {turn_at, look_at};
    for (int i = 0; i < 2; i++) {
        if (!at[i]) continue;
        float v = X86_MEMF32(controller + at[i]);
        if (v == 0) {
            rest[i] = 0;
            continue;
        }
        float want = v * k + rest[i], whole = std::trunc(want);
        rest[i] = want - whole;
        X86_MEMF32(controller + at[i]) = whole;
    }
}

X86_EXTERN_FUNC(__imp__sub_001A5260);
X86_FUNC(sub_001A5260) {
    uint32_t viewport = ctx.ecx, reset = X86_MEM32(ctx.esp + 4);
    __imp__sub_001A5260(ctx, base);
    if (reset) {
        if (g_pc.diagonal) DiagonalWalk(base, false);
        return;
    }
    uint32_t client = X86_MEM32(viewport + kClient);
    uint32_t list = client ? X86_MEM32(client + kViewports) : 0;
    int count = list && Readable(client + kViewports + 4, 4) ? int(X86_MEM32(client + kViewports + 4)) : 0;
    if (!list || count < 1 || count > 4 || !Readable(list, 4u * uint32_t(count))) return;
    // split screen: one viewport per player (the viewport array, its count after the data); which one this is
    int view = -1;
    for (int i = 0; i < count; i++)
        if (X86_MEM32(list + 4u * uint32_t(i)) == viewport) view = i;
    if (view < 0) return;
    uint32_t controller = Readable(viewport + kActor, 4) ? X86_MEM32(viewport + kActor) : 0;
    if (!Readable(controller, 0x400)) return;
    if (!view) roundResult.Poll(base, controller);
    PadLookPerSecond(base, controller, view);  // every player's stick look
    // the keyboard and mouse: the viewport of the player they are set on (Input Devices), player 1's if beyond the
    // players in play.
    int keys = input::KeyboardPort();
    if (view != (keys >= 0 && keys < count ? keys : 0)) return;
    uint32_t player = viewport;
    Learn(base, controller);

    // a game menu has the mouse: the front end (it draws 3D, but its controller has no pawn), the pause menu (the
    // game paused), or no 3D drawn. The cursor is free there and the view does not turn
    bool paused = Paused(base), pawn = g_pc.pawn && X86_MEM32(controller + g_pc.pawn);
    // widescreen.cpp: the front end (no pawn) and a cutscene (the camera on something other than the pawn) are shown
    // 4:3 as made; play is the monitor's shape
    uint32_t own = pawn ? X86_MEM32(controller + g_pc.pawn) : 0;
    // The stock client batches movement for up to three frames at 30 FPS.
    // Change only the local System Link client's send limit after possession.
    bool network_client = false;
    if (own && g_pc.net_mode) {
        uint32_t level = X86_MEM32(controller + g_pc.level);
        network_client = level && Readable(level + g_pc.net_mode, 1) &&
                         X86_MEM8(level + g_pc.net_mode) == 3;  // NM_Client
    }
    bool diagonal_ready = false;
    if (network_client || g_pc.diagonal)
        diagonal_ready = DiagonalWalk(base, network_client && KeyboardDiagonalWalk());
    SetNetworkClient(network_client, diagonal_ready);
    if (network_client && g_pc.client_rate) {
        uint32_t rate = controller + g_pc.client_rate;
        if (Readable(rate, 4) && X86_MEMF32(rate) == 15.0f) {
            X86_MEMF32(rate) = 60.0f;
            LOGR("System Link: client movement limit raised from 15 to 60 Hz");
            LOGR("System Link: keyboard diagonal walk %s", diagonal_ready ? "enabled" : "slow fallback");
        }
    }
    uint32_t target = g_pc.view_target ? X86_MEM32(controller + g_pc.view_target) : 0;
    bool cutscene = pawn && target && target != own;
    static int was_shape = -1;
    int shape = !pawn ? 0 : cutscene ? 1 : 2;
    if (shape != was_shape)
        LOGR("widescreen: %s (view target %08X, pawn %08X)",
             shape == 0 ? "front end, 4:3" : shape == 1 ? "cutscene, 4:3" : "play", target, own);
    was_shape = shape;
    // the pause menu is a full screen picture over play: 4:3 as made too (its pieces placed as the HUD's were split
    // apart; user screenshot, 2026-12-08)
    // and any menu page up: Abort's OK unpauses before the mission ends (MenuPageUp)
    SetShown43(shape != 2 || paused || MenuPageUp(base));
    bool menu = !pawn || paused || (!cutscene && !gpu::screen2d::Frame3D());
    static int was = -1;
    if (int(menu) != was) LOGR("mouse: %s (paused %d, pawn %d)", menu ? "game menu" : "play", int(paused), int(pawn));
    was = int(menu);
    input::SetGameMenu(menu);
    InGameMenu(menu);  // movement.cpp: the door's D-pad presses held back only in play
    MenusUpdate(ctx, base, menu, controller);  // menus.cpp: the cursor on the menu's items
    KeyIconsFrame(menu);  // key_icons.cpp: button icons as keys while the keyboard and mouse are used
    FireModeFrame();  // firemode.cpp: the Fire Mode key switches Single and Auto
    // a door beside the pawn (its m_Door, set by the door's trigger area): the game works it slowly with the D-pad, and
    // the wheel goes to the door there instead of the walking speed (movement.cpp NearDoor)
    {
        static uint32_t door_pawn = 0, door_at = 0;
        if (own != door_pawn) {
            door_pawn = own;
            door_at = own ? Offset(base, own, "m_Door") : 0;
            if (own) LOGR("rs3ba: m_Door +0x%X", door_at);
        }
        uint32_t door = own && door_at ? X86_MEM32(own + door_at) : 0;
        // Black Arrow sets m_Door in a wider area than Rainbow Six 3 (user, 2026-12-12: the wheel kept working the door
        // after walking through it, so it never stepped the speed). Its door prompt is the controller's circumstantial
        // action query (m_CurrentCircumstantialAction, one object kept; m_PlayerCurrentCA stays null here): its
        // aQueryTarget the thing aimed at, bHasAction and bInRange as the prompt shows. The wheel goes to the door only
        // with all of them and m_Door
        static uint32_t ca_controller = 0, ca_at = 0, ca_object = 0, target_at = 0;
        static uint32_t has_at = 0, has_mask = 0, range_at = 0, range_mask = 0;
        if (controller != ca_controller) {
            ca_controller = controller;
            ca_at = controller ? Offset(base, controller, "m_CurrentCircumstantialAction") : 0;
            ca_object = 0;
            if (controller) LOGR("rs3ba: m_CurrentCircumstantialAction +0x%X", ca_at);
        }
        uint32_t ca = controller && ca_at ? X86_MEM32(controller + ca_at) : 0;
        if (ca && ca != ca_object && Readable(ca, 0x100)) {
            ca_object = ca;
            target_at = Offset(base, ca, "aQueryTarget");
            bool h = BoolBit(base, ca, "bHasAction", has_at, has_mask);
            bool r = BoolBit(base, ca, "bInRange", range_at, range_mask);
            LOGR("rs3ba: query %08X: aQueryTarget +0x%X, bHasAction +0x%X %08X%s, bInRange +0x%X %08X%s", ca, target_at,
                 has_at, has_mask, h ? "" : " (not found)", range_at, range_mask, r ? "" : " (not found)");
        }
        bool live = ca && ca == ca_object;
        uint32_t target = live && target_at ? X86_MEM32(ca + target_at) : 0;
        bool has = live && has_mask && (X86_MEM32(ca + has_at) & has_mask);
        bool range = live && range_mask && (X86_MEM32(ca + range_at) & range_mask);
        static uint32_t door_was = 0, target_was = 0;
        static bool has_was = false, range_was = false;
        if (door != door_was || target != target_was || has != has_was || range != range_was) {
            static int told = 0;  // to confirm: the prompt up with all three
            if (told++ < 80)
                LOGR("rs3ba: door %08X, aimed at %08X, action %d, in range %d", door, target, int(has), int(range));
            door_was = door, target_was = target, has_was = has, range_was = range;
        }
        bool near = door && target && has && range;
        static bool near_was = false;
        if (near != near_was) LOGR("rs3ba: %s a door", near ? "beside" : "away from");
        near_was = near;
        NearDoor(near);
    }
    // Inventory key (game_info.cpp action 11, middle mouse): the runtime presses X with it, as Reload. The wheel's
    // script (R6InteractionInventoryMnu) starts m_fReloadTimer at 0.3 s on that press and opens the wheel when it runs
    // out with the key still down (let go sooner: a reload). Cut to 0.001 here, its Tick opens the wheel at once and no
    // reload follows. The object: the controller's m_InteractionInventory (looked up by name)
    if (input::RadialActionHeld() || SlotPicking()) {  // ... and a slot key (inventory.cpp)
        // the wheel's object is made again with each level (a mission restart): its fields once, the object each
        // time it changes (2026-12-11: slot keys kept the first level's, and later their wheel showed and gave up)
        static uint32_t learned = 0, inventory_at = 0, timer_at = 0, wheel = 0, show_at = 0, show_mask = 0;
        if (learned != controller) {
            learned = controller;
            inventory_at = Offset(base, controller, "m_InteractionInventory");
            timer_at = 0;
        }
        uint32_t inventory = inventory_at ? X86_MEM32(controller + inventory_at) : 0;
        if (inventory && Readable(inventory, 0x100)) {
            if (!timer_at) {
                timer_at = Offset(base, inventory, "m_fReloadTimer");
                LOGR("rs3ba: inventory: controller +0x%X -> %08X, m_fReloadTimer +0x%X", inventory_at, inventory, timer_at);
                bool found = BoolBit(base, inventory, "m_bShowMenu", show_at, show_mask);
                LOGR("rs3ba: inventory: m_bShowMenu +0x%X bit %08X%s", show_at, show_mask, found ? "" : " (not found)");
                if (!found) show_mask = 0;
            }
            if (inventory != wheel && show_mask) {
                wheel = inventory;
                SlotWheel(inventory, show_at, show_mask);
                LOGR("rs3ba: inventory: the wheel %08X", inventory);
            }
            float timer = timer_at ? X86_MEMF32(inventory + timer_at) : 0;
            if (timer > 0.002f && timer <= 0.3f) {
                X86_MEMF32(inventory + timer_at) = 0.001f;
                static int told = 0;
                if (told++ < 5) LOGR("rs3ba: inventory: timer %.3f cut, the wheel opens at once", timer);
            }
        }
    }
    // Toggle HUD (game_info.cpp key action 8, H): the overlay's Hide HUD switched and saved, on the press (in play
    // only: ActionHeld is false in menus), as in GR2 and AARoaS
    {
        static bool hud_was = false;
        bool hud_now = input::ActionHeld(8);
        if (hud_now && !hud_was) {
            app::Get().hide_hud = !app::Get().hide_hud;
            app::Save();
            LOGR("rs3ba: Hide HUD %s", app::Get().hide_hud ? "on" : "off");
        }
        hud_was = hud_now;
    }
    static bool made = (AddOverlayMakers(), true);  // overlays.cpp: the scope remade round for each wide shape
    (void)made;
    // overlays.cpp: the scope image for the frame's shape on, the others off
    const char* scope = ScopeGroup(app::Widescreen(), app::WideAspect());
    for (const char* g : {"scope16x9", "scope16x10", "scope21x9", "scope32x9"})
        gpu::texturedumper::SetPackGroup(g, scope && std::strcmp(scope, g) == 0);

    // movement.cpp: the keys walk at the game's lowest step, the pawn's walking speeds scaled to the speed wanted
    // (back to the game's own when the keys move nothing or run, so a controller walks as it always did)
    {
        static uint32_t last_pawn = 0, walking = 0, crouched = 0;
        static float walking_own = 0, crouched_own = 0;
        uint32_t p = pawn ? X86_MEM32(controller + g_pc.pawn) : 0;
        static int tries = 0;  // a pawn just spawned can have no fields yet (measured: all 0 once): asked again
        if (p && p != last_pawn) {
            last_pawn = p;
            walking = Offset(base, p, "m_fWalkingSpeed");
            crouched = Offset(base, p, "m_fCrouchedWalkingSpeed");
            walking_own = walking ? X86_MEMF32(p + walking) : 0;
            crouched_own = crouched ? X86_MEMF32(p + crouched) : 0;
            bool found = walking && crouched && walking_own > 0 && crouched_own > 0;
            if (found) tries = 0;
            else if (++tries < 36000) last_pawn = 0;
            if (found || tries == 1 || tries == 36000) LOGR("move: pawn %08X m_fWalkingSpeed +0x%X (%g), m_fCrouchedWalkingSpeed +0x%X (%g)", p, walking,
                 walking_own, crouched, crouched_own);
        }
        if (p && walking && crouched && walking_own > 0 && crouched_own > 0) {
            float scale = menu ? 1.0f : WalkScale();
            X86_MEMF32(p + walking) = walking_own * scale;
            X86_MEMF32(p + crouched) = crouched_own * scale;
        }
    }

    SwayViewport(player);  // sway.cpp: the raw sticks are the viewport's in Black Arrow
    SwayUpdate(!menu);  // sway.cpp: the weapon's lean from the keyboard and mouse

    // Persistent bodies (2026-12-11; Settings::persistent_bodies). Measured: the game deletes a dead pawn
    // Black Arrow (2026-12-12): RS3's test 0x1C3EE8 is 0x23E338 here, its fields 8 further (+0x35C bits 0x200 / 0x400 /
    // 0x800, +0x318, the drawn frame +0x28C set at death 0x270CDA, the frame count [0x585E00]). RS3's notes:
    // (m_bIsDeadBody, +0x354 bit 0x200) once it has gone 60 frames undrawn: 0x1C3EE8 (and the same at 0x1E9A03) takes a
    // body not yet hidden (bit 0x400), not m_bDeleteAsSoonAsDead (0x800) and not +0x310 == 1, compares the frame count
    // [0x4B8950] with the frame it was last drawn (+0x284, set at death 0x1F6E1A and when drawn 0x1EB26C), and past 60
    // sets m_bDeadBodyHidden and calls XLevel's DestroyActor (vtable +0xA0). So bodies vanished as soon as one looked
    // away (user). The newest N bodies have +0x284 kept at the last frame here, each frame, so the test never passes;
    // the current frame is never written: the level renderer (0x34E849) takes "drawn this frame" from it. Pawns are
    // found in the level's actor array (XLevel's Actors, found by its first entry, LevelInfo: this engine has no
    // PawnList), each class checked once for m_bIsDeadBody. Older bodies past N are left to the game.
    {
        struct Body {
            uint32_t order = 0;  // when it was first seen dead (a count)
            bool seen = false;
        };
        static std::unordered_map<uint32_t, Body> bodies;
        static std::unordered_map<uint32_t, bool> pawn_class;
        static uint32_t at_list = 0, at_xlevel = 0, at_dead = 0, m_dead = 0, learned_level = 0, deaths = 0;
        constexpr uint32_t kHidden = 0x400, kDeleteSoon = 0x800, kDrawnFrame = 0x28C, kFrames = 0x585E00;
        uint32_t level = g_pc.level ? X86_MEM32(controller + g_pc.level) : 0;
        uint32_t own = pawn ? X86_MEM32(controller + g_pc.pawn) : 0;
        if (level && own && level != learned_level && Readable(level, 0x40)) {
            learned_level = level;
            bodies.clear();
            pawn_class.clear();
            at_list = 0;
            at_xlevel = Offset(base, own, "XLevel");
            uint32_t x = at_xlevel ? X86_MEM32(own + at_xlevel) : 0;
            for (uint32_t off = 0x20; x && off < 0x200 && Readable(x + off, 12); off += 4) {
                uint32_t data = X86_MEM32(x + off), num = X86_MEM32(x + off + 4), max = X86_MEM32(x + off + 8);
                if (num && num <= max && max < 200000 && Readable(data, 4) && X86_MEM32(data) == level) {
                    at_list = off;
                    break;
                }
            }
            BoolBit(base, own, "m_bIsDeadBody", at_dead, m_dead);
            LOGR("bodies: XLevel +0x%X, Actors at XLevel +0x%X (%u), m_bIsDeadBody +0x%X %08X", at_xlevel, at_list,
                 at_list ? X86_MEM32(X86_MEM32(own + at_xlevel) + at_list + 4) : 0, at_dead, m_dead);
            if (at_dead != 0x35C || m_dead != 0x200) LOGR("bodies: not the measured layout: bodies left to the game");
        }
        uint32_t keep = app::Get().persistent_bodies;
        bool ready = level == learned_level && own && at_list && at_dead == 0x35C && m_dead == 0x200;
        if (ready && Readable(X86_MEM32(own + at_xlevel) + at_list, 8)) {
            for (auto& [k, b] : bodies) b.seen = false;
            uint32_t x = X86_MEM32(own + at_xlevel), actors = X86_MEM32(x + at_list), count = X86_MEM32(x + at_list + 4);
            for (uint32_t i = 0; i < count && Readable(actors + i * 4, 4); i++) {
                uint32_t a = X86_MEM32(actors + i * 4);
                if (!a || !Readable(a, 0x400)) continue;
                uint32_t cls = X86_MEM32(a + kObjClass);
                auto it = pawn_class.find(cls);
                if (it == pawn_class.end()) it = pawn_class.emplace(cls, Offset(base, a, "m_bIsDeadBody") == 0x35C).first;
                if (!it->second || !(X86_MEM32(a + 0x35C) & m_dead) || (X86_MEM32(a + 0x35C) & kHidden)) continue;
                auto [b, added] = bodies.try_emplace(a);
                if (added) {
                    b->second.order = ++deaths;
                    if (X86_MEM32(a + 0x35C) & kDeleteSoon) LOGR("bodies: %08X dead, marked to go at once: left so", a);
                }
                b->second.seen = true;
            }
            uint32_t frame = X86_MEM32(kFrames), alive = 0;
            for (auto it = bodies.begin(); it != bodies.end();) {
                if (!it->second.seen) {
                    if (static int gone = 0; gone++ < 32) LOGR("bodies: %08X gone (%u kept now)", it->first, uint32_t(bodies.size() - 1));
                    it = bodies.erase(it);
                    continue;
                }
                alive++;
                ++it;
            }
            // the newest `keep` (kBodiesAll every one) held
            for (auto& [a, b] : bodies)
                if (keep && (keep == app::kBodiesAll || deaths - b.order < keep) && !(X86_MEM32(a + 0x35C) & kDeleteSoon) &&
                    X86_MEM8(a + 0x318) != 1)
                    X86_MEM32(a + kDrawnFrame) = frame - 1;
            static uint32_t logged = 0;
            if (alive != logged) {
                LOGR("bodies: %u in the level, the newest %u kept (setting %u)", alive,
                     keep == app::kBodiesAll ? alive : std::min(alive, keep), keep);
                logged = alive;
            }
        }
    }

    // Leaning from the keyboard (2026-12-06, smoothed 2026-12-07; movement.cpp PeekPress hands over every Q/E press in
    // play). The game refuses a lean press while the stick moves, and its own lean (a controller's D-pad) eases at its
    // own pace: measured standing, 0.11 s before it starts, then in at 3.4/s and out at 2.2/s, and it cannot switch
    // sides. So the keys' lean is paced here (standing the game's own, below). Measured: the pawn's state byte +0x563
    // (m_bWantsToPeek's) 0x01 none, 0x07 easing in, 0x03 leaned, 0x05 easing out; +0x354 0x80 left, 0x100 leaned; the
    // controller's +0x5EC 0x1 left, 0x2 right. Setting only the state left it "easing in" for good, blocking every
    // press after. So a press sets the flags and the state and eases m_fPeeking here, then the end state the game
    // keeps (leaned or none); if the game changes the state itself (a run) it is left to it. One pace for every
    // lean, kLeanTime per side's worth: in, out, and a switch twice that (the user: a switch while moving was quick,
    // a lean while walking faster than standing, a stutter at times). For 0.15 s after a press while moving a lower
    // speed is raised back (a lean stopped the pawn)
    {
        constexpr uint32_t kLeanLeft = 0x1, kLeanRight = 0x2, kSideLeft = 0x80, kLeaned = 0x100;
        // the lean's two bits of the state byte (2026-12-11, measured: leaned 0x02, easing in 0x06, out 0x04). The byte holds
        // other flags too (0x01 normally set, 0x40 at times: m_bAim, m_bPeekingTransition and m_bWantsToPeek share it;
        // logged at a pawn's first update): compared whole, after a door it read 00 then 41 and every lean press was
        // refused until a shot set it back (the user). Only these bits are read and written
        constexpr uint8_t kLeanBits = 0x06, kNone = 0x00, kIn = 0x06, kOut = 0x04, kHeld = 0x02;
        auto lean_state = [&](uint32_t pawn_at) { return uint8_t(X86_MEM8(pawn_at) & kLeanBits); };
        auto set_state = [&](uint32_t pawn_at, uint8_t v) { X86_MEM8(pawn_at) = uint8_t((X86_MEM8(pawn_at) & ~kLeanBits) | v); };
        constexpr float kLeanTime = 0.28f;  // s for 0 to a side (the walk animation's own blend is about 0.27 s)
        static uint32_t last_pawn = 0, velocity = 0, peeking = 0, flags = 0, state_at = 0, side_at = 0;
        static float vx = 0, vy = 0, from = 0, to = 0, length = 0;
        static uint8_t easing = 0;  // the state set while easing here, 0 none
        static bool crossing = false;  // a switch not yet past the middle: the walk shows no side yet
        static std::chrono::steady_clock::time_point started, pressed;
        static bool holding = false;
        // Standing, the game's own lean (2026-12-07): the view's shift standing is the lean animation (StandPeekRight
        // / Left on the pawn's peeking channel, the script's PlayPeekingAnim), which only the game's lean plays: a
        // standing lean run here tilted the view with the eye left where it was (measured: 52.6 aside through a
        // switch, or centred). So a press standing taps the D-pad side (movement.cpp TapPeek); once the game takes
        // it (the state easing) the game eases and ends it at its own pace (below). A switch is the
        // lean ended, then the other side tapped. A press while the game eases waits for it to end
        static bool gm_on = false, gm_taken = false;
        static int gm_target = 0;
        static std::chrono::steady_clock::time_point gm_tap;
        // The view's sideways shift while moving is the walk animation (measured over time): leaned standing,
        // starting to walk the game sets MovementAnims (+0x42C, 4 names) to the lean's walk set (right:
        // StandPeekRWalkFront, ...RWalkRight, Front, Right = 0x2073 0x2083 0x2073 0x2083) and the eye stays 52 aside;
        // a lean eased in while walking kept the plain walk set (eye centred) until the pawn stopped. The set blends
        // in about 0.27 s (the eye 3 -> 51). So while walking (not running: the game's) the set follows the lean
        // here: the lean's set leaning (crouched: CrouchPeek...), the plain one otherwise (the last the game used),
        // and a switch shows the plain set until the tilt passes the middle (it had swapped at the press, the eye
        // leading the tilt)
        static uint32_t anims_at = 0, coll_h = 0, crouch_h = 0;
        static uint32_t plain[2][4] = {};  // the game's own walk set, standing and crouched
        uint32_t p = pawn ? X86_MEM32(controller + g_pc.pawn) : 0;
        if (p != last_pawn) {
            last_pawn = p;
            easing = 0;
            holding = false;
            crossing = false;
            gm_on = false;
            if (p) {
                anims_at = Offset(base, p, "MovementAnims");
                coll_h = Offset(base, p, "CollisionHeight");
                crouch_h = Offset(base, p, "CrouchHeight");
                velocity = Offset(base, p, "Velocity");
                peeking = Offset(base, p, "m_fPeeking");
                flags = Offset(base, controller, "m_bPeekRight");
                uint32_t wants = Offset(base, p, "m_bWantsToPeek");
                static bool told_bits = false;
                if (wants && !told_bits) {  // which bit of the state byte each flag is (to name 0x01 and 0x40)
                    told_bits = true;
                    for (const char* n : {"m_bAim", "m_bPeekingTransition", "m_bWantsToPeek", "m_bPostureTransition",
                                          "m_bWeaponTransition", "m_bPawnSpecificAnimInProgress", "m_bChangingStance"}) {
                        uint32_t at = 0, mask = 0;
                        if (BoolBit(base, p, n, at, mask)) LOGR("peek: %s +0x%X mask %08X", n, at, mask);
                    }
                }
                state_at = wants ? wants + 3 : 0;
                side_at = Offset(base, p, "m_bPeekingLeft");
                static int tries = 0;  // a pawn just spawned can have no fields yet: asked again
                bool found = velocity && peeking && flags && state_at && side_at;
                if (found) tries = 0;
                else if (++tries < 36000) last_pawn = 0;
                if (found || tries == 1 || tries == 36000) {
                    LOGR("peek: flags +0x%X, m_fPeeking +0x%X, state +0x%X, side +0x%X", flags, peeking, state_at, side_at);
                    LOGR("peek: MovementAnims +0x%X, CollisionHeight +0x%X, CrouchHeight +0x%X", anims_at, coll_h, crouch_h);
                    uint32_t a, b;
                    PeekWalkNames(base, false, false, a, b);  // looked up now, not at the first press (a scan)
                }
            }
        }
        bool ready = p && velocity && peeking && flags && state_at && side_at && !menu;
        g_lean_play = ready;
        auto clock_now = std::chrono::steady_clock::now();
        // One lean at a time (2026-12-07; the user: keys pressed while a lean eased, a release and a press as it
        // stopped, a lean right after another as it centred, jerked and stuck the view, sometimes the tilt without the
        // shift). The keys set only where the lean should go: Toggle, a press flips it (any key stands a lean up, the
        // other side then takes a press of its own); Hold (the overlay's Lean; movement.cpp HoldSide), the last lean key pressed while it is
        // held, else the middle (never across to the other key on a release: the user). The lean is moved there one
        // transition at a time: the next starts only when the last has ended and kSettle has passed, standing or
        // moving chosen as it starts and kept to its end (a press as the pawn stopped had gone on as a walking lean
        // standing: the tilt without the shift). Moving, a switch is one ease through the middle; standing, the lean
        // ended, then the other side. A run is the game's: nothing starts while running, and when the game ends a
        // lean itself (a run) the side wanted on Toggle becomes the middle
        constexpr float kSettle = 0.1f;
        static int want_toggle = 0, settled = 0;
        static std::chrono::steady_clock::time_point settle_until;
        static bool press_from_run = false;
        int s = TakePeekStarted();
        if (s == 2 || s == -2) {  // the press ended a run (movement.cpp): its speed not held, the walk's
            s /= 2;
            press_from_run = true;
        } else if (s) {
            press_from_run = false;
        }
        float speed = 0;
        if (ready) {
            float cx = X86_MEMF32(p + velocity), cy = X86_MEMF32(p + velocity + 4);
            speed = std::sqrt(cx * cx + cy * cy);
        }
        auto start_game = [&](int target, int tap) {  // the game's lean, standing
            TapPeek(tap);
            gm_on = true;
            gm_taken = false;
            gm_target = target;
            gm_tap = clock_now;
        };
        auto ended = [&](int side, float wait) {  // a transition over: the next after a moment
            settled = side;
            settle_until = clock_now + std::chrono::milliseconds(int(wait * 1000));
        };
        if (!ready) gm_on = false;
        if (gm_on && ready) {
            uint8_t st = lean_state(p + state_at), want = gm_target ? kIn : kOut;
            if (!gm_taken) {
                if (st == want) {
                    gm_taken = true;
                    to = float(gm_target);
                    started = clock_now;
                } else if (clock_now - gm_tap > std::chrono::milliseconds(400)) {
                    LOGR("peek: the game took no tap (state %02X)", st);
                    gm_on = false;
                    ended(settled, 0.5f);
                }
            }
            if (gm_taken) {
                float secs = std::chrono::duration<float>(clock_now - started).count();
                if (st == want) {
                    // The game eases and ends its lean itself, at its own pace: the shift and the view's height are
                    // the lean animation (in 0.49 s, out 0.55 s, measured), m_fPeeking paced to it. Tried 2026-12-07:
                    // m_fPeeking on a 0.28 s, then 0.4 s curve here: the tilt ran ahead, and at zero before the
                    // animation was done the next crouch jerked the view (the user; not at the game's pace); ended
                    // here at the tilt's end left the eye fixed (crouching kept the standing view). So only if the
                    // game has not ended it well after
                    if (secs > 1.0f) {
                        LOGR("peek: standing lean to %.0f: the game did not end it, ended here", to);
                        uint32_t sw = X86_MEM32(p + side_at);
                        X86_MEM32(p + side_at) = to != 0 ? (sw | kLeaned) : (sw & ~(kLeaned | kSideLeft));
                        set_state(p + state_at, to != 0 ? kHeld : kNone);
                    }
                } else {
                    LOGR("peek: standing lean to %.0f in %.2f s (state %02X)", to, secs, st);
                    gm_on = false;
                    ended(st == kHeld ? gm_target : 0, kSettle);
                }
            }
        }
        if (ready) {
            uint8_t st = lean_state(p + state_at);
            int cur = st == kHeld ? ((X86_MEM32(p + side_at) & kSideLeft) ? -1 : 1) : 0;
            bool idle = !easing && !gm_on && (st == kNone || st == kHeld);
            if (idle && cur != settled) {  // changed by the game itself (a run, a controller): taken as it is
                settled = cur;
                want_toggle = cur;
            }
            // Toggle: a press while a lean is wanted stands up, either key (2026-12-11; the user: E then Q went right to
            // left at once, which leaned the wrong way by accident and bugged out at times). The other side takes a
            // second press. Each press logged with what the lean was doing, to catch the times it bugs out
            if (s) {
                int was = want_toggle;
                want_toggle = was ? 0 : s;
                LOGR("peek: key %s: wanted %d -> %d (now %d, state %02X%s%s, speed %.0f)", s < 0 ? "left" : "right", was,
                     want_toggle, cur, X86_MEM8(p + state_at), easing ? ", easing" : "", gm_on ? ", game easing" : "", speed);
            }
            // Hold: the keys steer only when what they hold changes, so a lean the game made itself (the controller's D-pad,
            // taken above as want_toggle) is kept; following HoldSide every update ended it, no key being held (user: a
            // controller lean no longer kept while walking slowly, 2026-12-15; log: "standing, lean -1 to 0 (wanted 0)")
            static int last_hold = 0;
            bool hold = app::Get().lean_mode == 0;
            if (hold) {
                int hs = HoldSide();
                if (hs != last_hold) want_toggle = hs;
                last_hold = hs;
            }
            int want = want_toggle;
            bool running = Running(base, controller);
            if (idle && clock_now >= settle_until && want != cur && !(running && want)) {
                if (speed < 1.0f && !KeysMoving()) {
                    start_game(cur ? 0 : want, cur ? cur : want);  // a switch: this one ends the lean
                    LOGR("peek: standing, lean %d to %d (wanted %d)", cur, cur ? 0 : want, want);
                } else {
                    int target = want;
                    uint32_t word = X86_MEM32(controller + flags) & ~(kLeanLeft | kLeanRight);
                    if (target) word |= target > 0 ? kLeanRight : kLeanLeft;
                    X86_MEM32(controller + flags) = word;
                    uint32_t sw = X86_MEM32(p + side_at) & ~kLeaned;
                    if (target) sw = target < 0 ? (sw | kSideLeft) : (sw & ~kSideLeft);
                    X86_MEM32(p + side_at) = sw;
                    easing = target ? kIn : kOut;
                    set_state(p + state_at, easing);
                    from = X86_MEMF32(p + peeking);
                    // The first lean while moving after a standing one: the walk's lean set was not shown until the
                    // lean was "leaned" (measured: the eye still 0.28 s, then the shift after the tilt; every later one
                    // shifted with the tilt; no pawn variable differed but Touching's count). Tried 2026-12-07: the
                    // state leaned for one update first, nothing; with the leaned flag (+0x354 0x100) for 2 updates
                    // the set was taken, but the game put the tilt at full for 50 ms (a jerk). So the flag is set from
                    // the press (the state easing in, the tilt written each update)
                    if (target && std::fabs(from) < 0.01f) X86_MEM32(p + side_at) |= kLeaned;
                    to = float(target);
                    length = std::fabs(to - from) * kLeanTime;
                    crossing = target && from * to < 0;
                    started = clock_now;
                    vx = X86_MEMF32(p + velocity);
                    vy = X86_MEMF32(p + velocity + 4);
                    pressed = clock_now;
                    holding = !press_from_run && speed > 1.0f;
                    press_from_run = false;
                    LOGR("peek: moving, lean %d to %d over %.2f s", cur, target, length);
                }
            }
        }
        if (easing && ready) {

            if (lean_state(p + state_at) != easing) {  // the game took over (a run cancelling the lean)
                LOGR("peek: the game changed the state to %02X", X86_MEM8(p + state_at));
                settled = 99;  // taken from the game once it settles
                easing = 0;
                crossing = false;
            } else {
                // even in pace, soft at both ends: half straight, half smoothstep
                float t = length > 0 ? std::min(std::chrono::duration<float>(clock_now - started).count() / length, 1.0f)
                                     : 1.0f;
                float e = 0.5f * t + 0.5f * t * t * (3.0f - 2.0f * t);
                float now_peek = from + (to - from) * e;
                X86_MEMF32(p + peeking) = now_peek;
                if (crossing && now_peek * to >= 0) crossing = false;
                if (t >= 1.0f) {
                    uint32_t sw = X86_MEM32(p + side_at);
                    X86_MEM32(p + side_at) = to != 0 ? (sw | kLeaned) : (sw & ~(kLeaned | kSideLeft));
                    set_state(p + state_at, to != 0 ? kHeld : kNone);
                    LOGR("peek: eased to %.0f", to);
                    ended(int(to), kSettle);
                    easing = 0;
                    crossing = false;
                }
            }
        } else if (!ready) {
            easing = 0;
            crossing = false;
        }
        // the walk set follows the lean while walking (not running: the game's run, and a run ends a lean)
        if (ready && anims_at && speed > 1.0f && !Running(base, controller)) {
            uint8_t st = lean_state(p + state_at);
            int side = 0;  // the side the walk shows
            if (easing == kIn && !crossing) side = to > 0 ? 1 : -1;
            else if (!easing && (st == kHeld || st == kIn)) side = (X86_MEM32(p + side_at) & kSideLeft) ? -1 : 1;
            bool crouched = coll_h && crouch_h && X86_MEMF32(p + coll_h) <= X86_MEMF32(p + crouch_h) + 0.5f;
            uint8_t* set = base + uint32_t(p + anims_at);  // 4 names
            uint32_t want[4] = {};
            if (side) {
                uint32_t front = 0, right = 0;
                PeekWalkNames(base, crouched, side < 0, front, right);
                if (front && right) {
                    uint32_t lean[4] = {front, right, front, right};
                    std::memcpy(want, lean, sizeof want);
                }
            } else if (IsPeekWalkName(base, X86_MEM32(p + anims_at))) {
                std::memcpy(want, plain[crouched], sizeof want);  // 0s when none seen yet: left as it is
            } else if (X86_MEM32(p + anims_at)) {
                std::memcpy(plain[crouched], set, sizeof want);
            }
            if (want[0] && std::memcmp(set, want, sizeof want) != 0) {
                std::memcpy(set, want, sizeof want);
                LOGR("peek: walk anims %X %X %X %X (%s)", want[0], want[1], want[2], want[3],
                     side > 0 ? "right" : side < 0 ? "left" : "plain");
            }
        }
        if (holding && ready && clock_now - pressed < std::chrono::milliseconds(150)) {
            float cx = X86_MEMF32(p + velocity), cy = X86_MEMF32(p + velocity + 4);
            float was = std::sqrt(vx * vx + vy * vy), is = std::sqrt(cx * cx + cy * cy);
            if (is < was) {
                if (is > 1.0f) {
                    X86_MEMF32(p + velocity) = cx * (was / is);
                    X86_MEMF32(p + velocity + 4) = cy * (was / is);
                } else {
                    X86_MEMF32(p + velocity) = vx;
                    X86_MEMF32(p + velocity + 4) = vy;
                }
            }
        } else {
            holding = false;
        }
    }

    // the pawn's Physics: 9 on a ladder, 10 while climbing one (measured 2026-12-09), looked up for each new pawn
    static uint32_t physics_at = 0, physics_pawn = 0;
    uint32_t own_pawn = pawn ? X86_MEM32(controller + g_pc.pawn) : 0;
    if (own_pawn && own_pawn != physics_pawn && Readable(own_pawn, 0x400)) {
        physics_pawn = own_pawn;
        physics_at = Offset(base, own_pawn, "Physics");
    }
    int physics = own_pawn && physics_at ? int(X86_MEM8(own_pawn + physics_at)) : -1;
    // freelook.cpp: Free Look (game_info.cpp key action 9, Alt) in play, off a ladder (the ladder's look is its own, below)
    // off in split screen: its view and crosshair moves are one per frame and turned every player's view (user, 2026-12-14)
    FreeLookHeld(count == 1 && !menu && own_pawn && !cutscene && physics != 9 && physics != 10 && input::ActionHeld(9));

    float dx, dy;
    if (!input::TakeMouse(dx, dy) || menu || !g_pc.rotation) return;
    const app::Settings& s = app::Get();
    dx *= s.invert_mouse_x ? -s.mouse_x : s.mouse_x;
    dy *= s.invert_mouse_y ? s.mouse_y : -s.mouse_y;  // screen down, look down
    // zoomed (a scope) the turn slows by the angle, as Unreal's own mouse look does. The zoom sets DefaultFOV to the
    // zoomed angle too (measured 2026-12-06: 90 -> 25.71 with DesiredFOV, FovAngle easing between), so the unzoomed
    // angle is the widest DefaultFOV seen (90)
    float zoom = 1.0f;
    if (g_pc.fov && g_pc.default_fov) {
        float fov = X86_MEMF32(controller + g_pc.fov), def = X86_MEMF32(controller + g_pc.default_fov);
        if (def > 1 && def < 179) g_pc.wide_fov = std::max(g_pc.wide_fov, def);
        if (fov > 1 && fov < 179 && g_pc.wide_fov > 1) zoom = std::min(fov / g_pc.wide_fov, 1.0f);
    }
    float ux = dx * kUnitsPerCount * zoom + g_rest_x, uy = dy * kUnitsPerCount * zoom + g_rest_y;
    int32_t ix = int32_t(ux), iy = int32_t(uy);
    g_rest_x = ux - float(ix);
    g_rest_y = uy - float(iy);
    if (FreeLookTurn(ix, iy)) return;  // freelook.cpp: held, the mouse turns the camera alone
    // On a ladder the game sets the controller's Rotation to the pawn's facing every frame (the mouse's turn was
    // thrown away; the user, 2026-12-09). A controller's right stick turns the pawn's own look offset there instead:
    // yaw at pawn +0x4AC, an int copied to +0x670 a frame on (measured: stick left 0, -1, -2, -4 ...). The game keeps
    // it within 10923 (60 degrees) each way, but one past the right end it sets to the left end (the view snapped
    // back; measured: 11085 -> -10923), so the mouse keeps it inside. Up and down: the pitch
    // beside it, below
    if (physics == 9 || physics == 10) {
        // Black Arrow (2026-12-12): by name, R6Pawn.m_rRotationOffset (Pitch, Yaw, Roll; RS3's +0x4A8 by measure)
        static uint32_t offset_pawn = 0, offset_at = 0;
        if (own_pawn != offset_pawn) {
            offset_pawn = own_pawn;
            offset_at = Offset(base, own_pawn, "m_rRotationOffset");
            LOGR("rs3ba: m_rRotationOffset +0x%X", offset_at);
        }
        if (!offset_at) return;
        uint32_t look = own_pawn + offset_at + 4;
        int32_t was = int32_t(X86_MEM32(look));
        X86_MEM32(look) = uint32_t(std::clamp(was + ix, -10923, 10923));
        // the pitch before it (+0x4A8, to +0x66C), kept by the game as 0 to 65535 (a little down is 65507) and by the
        // stick within 16384 (90 degrees) each way (measured). Taken as signed: as a plain int a look down was past
        // the limit and snapped up (the user, 2026-12-09)
        int32_t was_pitch = int16_t(X86_MEM32(look - 4));
        X86_MEM32(look - 4) = uint32_t(std::clamp(was_pitch + iy, -16384, 16384)) & 0xFFFFu;
        return;
    }
    uint32_t at = controller + g_pc.rotation;
    uint32_t pitch = X86_MEM32(at), yaw = X86_MEM32(at + 4);
    // pitch kept within a little of straight up and down; the game's own limits apply on
    int32_t p = int16_t(pitch), q = std::clamp(p + iy, -16000, 16000);
    X86_MEM32(at) = pitch + uint32_t(q - p);
    X86_MEM32(at + 4) = yaw + uint32_t(ix);
    SwayLook(ix, q - p);  // sway.cpp: the weapon leans with the turn, as with a controller
}
