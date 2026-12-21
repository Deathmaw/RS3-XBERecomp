// Hooks for default.xbe. A strong definition replaces the recompiled function at that address, for example:
//
// #include "xdk/hle.h"
//
// X86_EXTERN_FUNC(__imp__sub_00012345);
// X86_FUNC(sub_00012345) {
//     __imp__sub_00012345(ctx, base);  // the original
// }
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>

#include "app/app.h"
#include "core/log.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"
#include "xdk/live_match.h"
#include "xdk/live_community.h"

// FIX (2026-12-04): the disc security check XapiInitProcess makes (sub_000A03C2, called at 0xA05F3, no arguments,
// plain ret; success is eax >= 0). RS3's certificate (+0x1D8 bit 0) asks for READ DVD STRUCTURE of the disc's
// security sector, which loose game files cannot give, so it failed, XapiInitProcess took the bad media path and
// never mounted Z: (the INI files: "Core.Errors.MisingIni", the black screen). The game files stand in for the disc:
// pass it, as its own "no check needed" path does (0xA0406: eax 0).
X86_FUNC(sub_000A03C2) {
    LOG_FIRST(1, "rs3: disc security check passed (the game files stand in for the disc)");
    ctx.eax = 0;
    ctx.esp += 4;  // a full replacement pops the return address itself
}

// FIX (2026-12-04): movies at their own rate. The game decodes and advances one Bink frame per game frame
// (sub_002BC000: BinkDoFrame 0x4098F0, then BinkNextFrame 0x409F00, both stdcall, one argument), so above 30 fps they
// ran fast. The SDK's pacing (runtime\xdk\bink.cpp) asks the guest BinkWait, which RS3 does not link (BinkDoFrame is
// 0 in config\game.toml so it stays off): here a host clock does it. A frame is decoded and advanced only once the
// movie's frame time (Bink header: +0x14 FrameRate, +0x18 FrameRateDiv) has passed; otherwise both are skipped and
// the last decoded frame is shown again. Bink's sound plays on its own and is not touched.
namespace {
std::mutex g_bink_lock;
struct BinkPace {
    std::chrono::steady_clock::time_point next;
    bool held = false;
    uint32_t frame = 0;
};
std::unordered_map<uint32_t, BinkPace> g_bink;
}  // namespace

X86_EXTERN_FUNC(__imp__sub_004098F0);
X86_FUNC(sub_004098F0) {
    uint32_t bink = X86_MEM32(ctx.esp + 4);
    if (bink) {
        uint32_t rate = X86_MEM32(bink + 0x14), div = X86_MEM32(bink + 0x18);
        auto now = std::chrono::steady_clock::now();
        std::lock_guard<std::mutex> lock(g_bink_lock);
        auto [it, added] = g_bink.try_emplace(bink, BinkPace{now, false});
        uint32_t frame = X86_MEM32(bink + 0xC);
        bool restarted = frame < it->second.frame;  // a new movie at the same address
        it->second.frame = frame;
        if (added)
            LOGR("rs3: movie 0x%08X: %ux%u, %u frames, rate %u / %u, frame %u", bink, X86_MEM32(bink), X86_MEM32(bink + 4),
                 X86_MEM32(bink + 8), rate, div, frame);
        if (added || restarted) it->second.next = now;
        double fps = div ? double(rate) / div : 0;
        if (fps >= 5 && fps <= 120) {
            if (now < it->second.next) {
                it->second.held = true;
                ctx.eax = 0;
                ctx.esp += 8;
                return;
            }
            auto step = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / fps));
            // a long stall (loading) does not make the movie race to catch up
            it->second.next = std::max(it->second.next + step, now - step);
        }
        it->second.held = false;
    }
    __imp__sub_004098F0(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_00409F00);
X86_FUNC(sub_00409F00) {
    uint32_t bink = X86_MEM32(ctx.esp + 4);
    {
        std::lock_guard<std::mutex> lock(g_bink_lock);
        auto it = g_bink.find(bink);
        if (it != g_bink.end() && it->second.held) {
            it->second.held = false;
            ctx.esp += 8;
            return;
        }
    }
    __imp__sub_00409F00(ctx, base);
}

// Rainbow Six 3 uses the same account records as Black Arrow. The native
// login manager at 0x165BF0 retains its own selected-user array until
// XOnlineTaskClose. Only its logon task is handled here.
namespace {
struct Logon {
    uint32_t handle = 0;
    bool active = false;
    bool connected = false;
    live::Config account;
    uint32_t services[12]{};
    uint32_t selected_user = 0;
    uint32_t users() const { return handle + 0x20; }
    bool owns(uint32_t task) const { return active && task == handle; }
} logon;

void SetUser(uint8_t* record, const live::State& s) {
    uint64_t id = s.id ? s.id : 1; // temporary selection until the server replies
    std::memcpy(record, &id, sizeof id);
    std::memcpy(record + 0x0C, s.config.gamertag.c_str(), s.config.gamertag.size() + 1);
}
constexpr uint32_t kLogonFailed = 0x80151000;
constexpr uint32_t kConnected = 0x1510F0;
}

// XOnlineGetUsers, sixteen 0x70-byte records and a separate count.
X86_EXTERN_FUNC(__imp__sub_003877F6);
X86_FUNC(sub_003877F6) {
    auto s = live::Current();
    if (!s.config.enabled || X86_MEM32(ctx.esp) != 0x165B68)
        return __imp__sub_003877F6(ctx, base);
    uint32_t users = X86_MEM32(ctx.esp + 4), count = X86_MEM32(ctx.esp + 8);
    ctx.esp += 12;
    ctx.eax = 0x80004003;
    if (!users || !count) return;
    std::memset(base + users, 0, 0x700);
    X86_MEM32(count) = live::Valid(s.config) ? 1 : 0;
    if (X86_MEM32(count)) SetUser(base + users, s);
    ctx.eax = 0;
}

// XOnlineLogon
X86_EXTERN_FUNC(__imp__sub_00387801);
X86_FUNC(sub_00387801) {
    auto s = live::Current();
    if (!s.config.enabled || X86_MEM32(ctx.esp) != 0x165C4D)
        return __imp__sub_00387801(ctx, base);
    uint32_t users = X86_MEM32(ctx.esp + 4), out = X86_MEM32(ctx.esp + 20);
    auto services = X86_MEM32(ctx.esp + 8), count = X86_MEM32(ctx.esp + 12);
    ctx.esp += 24;
    ctx.eax = kLogonFailed;
    if (!users || !out || !live::Valid(s.config)) return;
    if (!logon.handle) logon.handle = mem::AllocSystem(0x20 + 4 * 0x70);
    if (!logon.handle) return;
    bool selected = false;
    std::memset(base + logon.users(), 0, 4 * 0x70);
    for (unsigned i = 0; i < 4; ++i) {
        auto offset = i * 0x70;
        if (std::memcmp(base + users + offset + 12, s.config.gamertag.c_str(), s.config.gamertag.size() + 1)) continue;
        SetUser(base + logon.users() + offset, s);
        logon.selected_user = users + offset;
        selected = true;
        break;
    }
    if (!selected) {
        LOGR("RS3 Live: selected account changed, reopen sign-in");
        return;
    }
    // Preserve the service list for the dedicated executable restart.
    if (count > 12 || (count && !stats::Buffer(services, count * 4))) return;
    std::memset(logon.services, 0, sizeof logon.services);
    if (count) std::memcpy(logon.services, base + services, count * 4);
    logon.account = s.config;
    logon.active = true;
    logon.connected = false;
    X86_MEM32(out) = logon.handle;
    live::SignIn(false);
    LOGR("RS3 Live: logon requested");
    ctx.eax = 0;
}

// XOnlineGetLogonState. Dedicated mode restarts the executable with a
// 0x1F4-byte snapshot. The next process signs in again using its settings.
X86_EXTERN_FUNC(__imp__sub_00387831);
X86_FUNC(sub_00387831) {
    if (!logon.connected) return __imp__sub_00387831(ctx, base);
    auto out = X86_MEM32(ctx.esp + 4);
    ctx.esp += 8;
    ctx.eax = kLogonFailed;
    if (!stats::Buffer(out, 0x1F4)) return;
    X86_MEM32(out) = 0x01F4014C;
    std::memcpy(base + out + 4, base + logon.users(), 4 * 0x70);
    std::memcpy(base + out + 0x1C4, logon.services, sizeof logon.services);
    ctx.eax = 0;
}

// The SDK normally unpacks the snapshot before comparing it against
// XOnlineGetUsers. Both calls must use the same provisional ID until the
// backend authenticates the newly launched process.
X86_EXTERN_FUNC(__imp__sub_0038783C);
X86_FUNC(sub_0038783C) {
    auto state = live::Current();
    if (!state.config.enabled || X86_MEM32(ctx.esp) != 0x165F07)
        return __imp__sub_0038783C(ctx, base);
    auto src = X86_MEM32(ctx.esp + 4), users = X86_MEM32(ctx.esp + 8);
    auto services = X86_MEM32(ctx.esp + 12), count = X86_MEM32(ctx.esp + 16);
    ctx.esp += 20;
    ctx.eax = kLogonFailed;
    if (!stats::Buffer(src, 0x1F4) || X86_MEM32(src) != 0x01F4014C ||
        !stats::Buffer(users, 0x1C0) || !stats::Buffer(count, 4) ||
        !stats::Buffer(services, 48) || !live::Valid(state.config)) return;
    std::memset(base + users, 0, 0x1C0);
    bool found = false;
    for (unsigned i = 0; i < 4; ++i) {
        auto name = base + src + 4 + i * 0x70 + 12;
        if (std::memcmp(name, state.config.gamertag.c_str(), state.config.gamertag.size() + 1)) continue;
        SetUser(base + users + i * 0x70, state);
        found = true;
        break;
    }
    if (!found) return;
    unsigned n = 0;
    while (n < 12 && X86_MEM32(src + 0x1C4 + n * 4)) ++n;
    if (n > X86_MEM32(count)) return;
    std::memcpy(base + services, base + src + 0x1C4, n * 4);
    X86_MEM32(count) = n;
    ctx.eax = 0;
}

// The dedicated engine has no viewport client. Mirror the original
// no-controller return before the function walks Client->Viewports[0].
X86_EXTERN_FUNC(__imp__sub_00180610);
X86_FUNC(sub_00180610) {
    auto engine = X86_MEM32(0x4DF704);
    auto client = engine ? X86_MEM32(engine + 0x44) : 0;
    auto list = client ? X86_MEM32(client + 0x30) : 0;
    if (!list || !X86_MEM32(list)) {
        ctx.esp += 4;
        return;
    }
    __imp__sub_00180610(ctx, base);
}

// XOnlineTaskContinue. The native manager at 0x166179 waits for
// XONLINE_S_LOGON_CONNECTION_ESTABLISHED and then asks for the result.
X86_EXTERN_FUNC(__imp__sub_003877E0);
X86_FUNC(sub_003877E0) {
    if (auto task = stats::Find(X86_MEM32(ctx.esp + 4))) {
        ctx.eax = stats::Poll(*task);
        ctx.esp += 8;
        return;
    }
    if (roster::Owns(X86_MEM32(ctx.esp + 4))) {
        auto caller = X86_MEM32(ctx.esp);
        ctx.eax = roster::Poll(X86_MEM32(ctx.esp + 4), caller == 0x162292 || caller == 0x1622A5 ||
                               caller == 0x162303 || caller == 0x162317);
        ctx.esp += 8;
        return;
    }
    if (auto task = match::Find(X86_MEM32(ctx.esp + 4))) {
        auto status = match::Poll(*task);
        ctx.eax = status == 1 ? 0x1500F0 : status;
        ctx.esp += 8;
        return;
    }
    if (!logon.owns(X86_MEM32(ctx.esp + 4))) return __imp__sub_003877E0(ctx, base);
    ctx.esp += 8;
    auto s = live::Current();
    ctx.eax = kLogonFailed;
    if (s.config != logon.account) return;
    if (s.phase == live::Phase::Pending) ctx.eax = 0;
    if (s.phase != live::Phase::SignedIn) {
        if (s.phase == live::Phase::Failed) LOGR("RS3 Live: %s", s.status.c_str());
        return;
    }
    if (!logon.connected) {
        for (unsigned i = 0; i < 4; ++i) {
            auto user = logon.users() + i * 0x70;
            if (base[user + 12]) SetUser(base + user, s);
        }
        // Keep the title's selected account (used for profile lookup) in sync.
        SetUser(base + logon.selected_user, s);
        for (auto& task : stats::tasks) task = {};
        logon.connected = true;
        LOGR("RS3 Live: community account authenticated");
    }
    match::Heartbeat();
    ctx.eax = kConnected;
}

// XOnlineLogonTaskGetResults
X86_EXTERN_FUNC(__imp__sub_00387810);
X86_FUNC(sub_00387810) {
    if (!logon.owns(X86_MEM32(ctx.esp + 4))) return __imp__sub_00387810(ctx, base);
    ctx.esp += 8;
    ctx.eax = logon.connected ? 0 : kLogonFailed;
}

// XOnlineGetLogonUsers
X86_EXTERN_FUNC(__imp__sub_0038781B);
X86_FUNC(sub_0038781B) {
    if (!logon.active || !logon.connected) return __imp__sub_0038781B(ctx, base);
    ctx.esp += 4;
    ctx.eax = logon.users();
}

// XOnlineTaskClose
X86_EXTERN_FUNC(__imp__sub_003877EB);
X86_FUNC(sub_003877EB) {
    if (auto task = stats::Find(X86_MEM32(ctx.esp + 4))) {
        *task = {};
        ctx.eax = 0;
        ctx.esp += 8;
        return;
    }
    if (roster::Owns(X86_MEM32(ctx.esp + 4))) {
        ctx.eax = 0;
        ctx.esp += 8;
        return;
    }
    if (auto task = match::Find(X86_MEM32(ctx.esp + 4))) {
        *task = {};
        ctx.eax = 0;
        ctx.esp += 8;
        return;
    }
    if (!logon.owns(X86_MEM32(ctx.esp + 4))) return __imp__sub_003877EB(ctx, base);
    xnet::StopLive();
    match::hosted = 0;
    logon.connected = false;
    logon.active = false;
    auto state = live::Current();
    if (state.config == logon.account && (state.phase == live::Phase::Pending || state.phase == live::Phase::SignedIn))
        live::SignOut();
    LOGR("RS3 Live: logon task closed");
    ctx.esp += 8;
    ctx.eax = 0;
}

// XOnlineGetServiceInfo. The title tracks service IDs locally.
// Never supply addresses for Microsoft's retired service endpoints.
X86_EXTERN_FUNC(__imp__sub_00387826);
X86_FUNC(sub_00387826) {
    if (!logon.connected || X86_MEM32(ctx.esp) != 0x1660AE)
        return __imp__sub_00387826(ctx, base);
    auto service = X86_MEM32(ctx.esp + 4);
    auto info = X86_MEM32(ctx.esp + 8);
    ctx.esp += 12;
    ctx.eax = kLogonFailed;
    if (!info || live::Current().phase != live::Phase::SignedIn) return;
    std::memset(base + info, 0, 12);
    X86_MEM32(info) = service;
    ctx.eax = 0;
}

// XOnlineNotificationSetState carries six stack words including a 64-bit
// session ID. Bit zero already reflects the in-game Appear Offline option.
X86_EXTERN_FUNC(__imp__sub_0038791E);
X86_FUNC(sub_0038791E) {
    if (!logon.active || !logon.connected || X86_MEM32(ctx.esp) != 0x165E8A)
        return __imp__sub_0038791E(ctx, base);
    auto slot = X86_MEM32(ctx.esp + 4);
    auto flags = X86_MEM32(ctx.esp + 8);
    ctx.esp += 28;
    ctx.eax = slot < 4 && base[logon.users() + slot * 0x70 + 12] &&
              live::Current().phase == live::Phase::SignedIn ? 1 : kLogonFailed;
    if (ctx.eax == 1) live::NativePresence(flags);
}

// When community Live is disabled, skip the automatic "Xbox Live sign in" screen ("NOT INITIALIZED", 2026-12-05). 0x352A60 runs after the profile: its
// Live check (0x306A80, the one XOnline call made, thunk 0x387A14 -> 0x38EA5D) fails with
// XONLINE_E_NOT_INITIALIZED (the runtime has no XOnline object [0x4C7EF8]), and then the sign-in screen opens when
// XNetGetEthernetLinkStatus says a cable is in (the runtime always does: system link needs it) and 0xD3E15 returns 1
// (its system setting 0x11 has no 0x04 flag). 0xD3E15 answers 2 to that one caller (return address 0x352AC7), as
// with the flag set: 0x352A60 returns 0, the way a console with no Live goes, straight to the menu. Its other caller
// (0x165530) gets the real answer.
X86_EXTERN_FUNC(__imp__sub_000D3E15);
X86_FUNC(sub_000D3E15) {
    if (X86_MEM32(ctx.esp) == 0x352AC7 && !live::Current().config.enabled) {
        static std::atomic<int> n{0};
        if (n++ < 3) LOGR("rs3: Xbox Live sign-in screen skipped");
        ctx.eax = 2;
        ctx.esp += 4;
        return;
    }
    __imp__sub_000D3E15(ctx, base);
}

namespace {
// a guest string at p as text: UTF-16 (Unreal's TCHAR on the Xbox) when its second byte is 0, else 8 bit
std::string GuestText(uint8_t* base, uint32_t p) {
    if (p < 0x10000 || (p >= 0x8000000 && p < 0x80000000) || p >= 0x84000000) return "(not a pointer)";
    std::string s;
    bool wide = X86_MEM8(p + 1) == 0;
    for (uint32_t i = 0; i < 400; i++) {
        uint32_t c = wide ? X86_MEM16(p + i * 2) : X86_MEM8(p + i);
        if (!c) break;
        s += c < 0x80 ? char(c) : '?';
    }
    return s;
}
}  // namespace

// Kept (cheap, names every fatal error; 2026-12-04): 0x16CB0 is Unreal's critical error handler (FOutputDeviceError::Serialize: sets
// GIsCriticalError 0x4DF22C, then loops forever at 0x16D00: the black screen after the loading screen). Logs the
// message and who raised it before the original runs.
X86_EXTERN_FUNC(__imp__sub_00016CB0);
X86_FUNC(sub_00016CB0) {
    uint32_t sp = ctx.esp;
    LOGR("rs3: critical error: \"%s\"", GuestText(base, X86_MEM32(sp + 4)).c_str());
    LOGR("rs3: critical error arg 2: 0x%08X \"%s\"", X86_MEM32(sp + 8), GuestText(base, X86_MEM32(sp + 8)).c_str());
    std::string who;
    for (int i = 0, n = 0; i < 96 && n < 10; i++) {
        uint32_t v = X86_MEM32(sp + i * 4);
        if (v < 0x11000 || v >= 0x433A00) continue;
        char b[12];
        std::snprintf(b, sizeof b, " %06X", v);
        who += b;
        n++;
    }
    LOGR("rs3: critical error, code addresses on the stack:%s", who.c_str());
    LOGR("rs3: critical error, ecx 0x%08X, arg 1 0x%08X", ctx.ecx, X86_MEM32(sp + 4));
    // text on the stack (a message formatted into a local buffer): runs of UTF-16 letters
    std::string text;
    for (uint32_t a = sp; a < sp + 0x1000; a += 2) {
        uint16_t c = X86_MEM16(a);
        text += c >= 0x20 && c < 0x7F ? char(c) : '|';
    }
    std::string run;
    for (char c : text + "|") {
        if (c != '|') { run += c; continue; }
        if (run.size() >= 6) LOGR("rs3: stack text: %s", run.c_str());
        run.clear();
    }
    __imp__sub_00016CB0(ctx, base);
}

// Skip Intros (2026-12-05). The boot (0x1A5DF9..0x1A5E27) plays movie cases 0 (Ubisoft logo), 1 (Red Storm logo)
// and 2 (RS_Intro) through the movie player 0x231640 (thiscall (case, 0, 0), ret 0xC), called from 0x1A5E05,
// 0x1A5E19, 0x1A5E2D. Pressing a button there (the skip check 0x16C1D0) still runs a 2 s fade per movie, so the hook
// does not call the player for them. What the player does for them:
// - case 0 starts a background prefetch (0x2F6F40, ecx = 1: thread 0x2F6EA0, handle [0x4DED48]; ~12 s, covered by
//   the unskippable logos) and sets [0x50B194] = 1. Started here, it ran into the menu load at once and crashed
//   (read of guest FFFFFFEC under 0x1A5E85, measured). Left out: the menu load (0x238FB5) starts it itself when its
//   done flags [0x4DED50] and [0x4DED54] are not both set, so it still runs, after the menu is loaded.
// - case 2 sets [0x4DECAC] = 1 (0x231A19) and every movie clears it at its end (0x23232F): it pauses the prefetch's
//   file copy (callback 0x2F5BB0 sleeps while it is set), so it stays 0 here. Left set, training froze (2026-12-05).
X86_EXTERN_FUNC(__imp__sub_00231640);
X86_FUNC(sub_00231640) {
    uint32_t from = X86_MEM32(ctx.esp), which = X86_MEM32(ctx.esp + 4);
    bool boot = from == 0x1A5E05 || from == 0x1A5E19 || from == 0x1A5E2D;
    if (!boot || which > 2 || !app::Get().skip_intros) return __imp__sub_00231640(ctx, base);
    if (which == 0) X86_MEM32(0x50B194) = 1;
    // the movie skip refusal: a press skips a movie unless [0x50B194] and [0x4DECA0] are set and [0x4DECAC] is clear
    // (0x2320DD), so the logos cannot be skipped while the prefetch starts. [0x4DECA0] starts at 1 and only the boot's
    // prefetch (thread 0x2F6EA0 with argument 1, 0x2F6ECC) clears it; started from the menu instead (argument 2) it
    // stayed 1 and every later movie, the missions' intros too, refused skips (measured 2026-12-11). Cleared here as
    // the boot would have
    if (which == 2) X86_MEM32(0x4DECA0) = 0;
    LOGR("rs3: intro movie %u skipped", which);
    ctx.esp += 16;  // return address and three arguments
}


// FIX (2026-12-15): saving crashed mid mission with "Marks kept longer" at 64x (user; it saved with the marks at
// Original). The save's export list (the saving linker's +0x94, 36-byte items, added by 0x5D0D0 from 0x2E15A9) starts
// sized to the loaded level's export count (14222 there), its storage in the special pool's texture memory (the 2 MB
// 1024x1024 texture 0x2C3B51 gives the pool 0x4DFF44), not GMalloc's. Every R6Decal the marks setting spawns
// (footprints.cpp) is an export: one past that count, 0x5D0D0 grows the list through GMalloc's Realloc (0x16800,
// vtable 0x4514BC [1]; thiscall pointer, size, tag; ret 0x0C), whose page table (+0x278, by the address's top byte)
// has no entry for the block, and it read address 0x12F0. A block GMalloc does not own is now given a new block of
// the size asked from its Malloc ([0]), the old contents copied (as far as they are mapped: the pool's memory runs on
// past the list), and the old block left to its owner.
X86_EXTERN_FUNC(__imp__sub_00016800);
X86_FUNC(sub_00016800) {
    uint32_t ptr = X86_MEM32(ctx.esp + 4), size = X86_MEM32(ctx.esp + 8), tag = X86_MEM32(ctx.esp + 0xC);
    if (!ptr || !size || X86_MEM32(ctx.ecx + (ptr >> 24) * 4 + 0x278)) {
        __imp__sub_00016800(ctx, base);
        return;
    }
    uint32_t ret = X86_MEM32(ctx.esp), allocator = ctx.ecx;
    X86Context saved = ctx;
    ctx.ecx = allocator;
    uint32_t fresh = kernel::CallGuest(ctx, X86_MEM32(X86_MEM32(allocator)), {size, tag});  // Malloc
    ctx = saved;
    uint32_t n = 0;
    while (n < size && mem::IsCommitted(ptr + n) && mem::IsCommitted(ptr + std::min(size, (n | 0xFFF) + 1) - 1))
        n = std::min(size, (n | 0xFFF) + 1);
    if (fresh) std::memcpy(base + fresh, base + ptr, n);
    static std::atomic<int> told{0};
    if (told++ < 8)
        LOGR("rs3: a block the allocator does not own (%08X) grown to %u bytes from %08X: new block %08X, %u bytes "
                 "copied (the save's list past the level's object count)", ptr, size, ret, fresh, n);
    ctx.eax = fresh;
    ctx.esp += 16;  // the return address and the three arguments (ret 0x0C)
}

#define MATCH_HOOK(address, words, function) \
    X86_EXTERN_FUNC(__imp__sub_##address); \
    X86_FUNC(sub_##address) { \
        if (!logon.active || !logon.connected) return __imp__sub_##address(ctx, base); \
        uint32_t args = ctx.esp + 4; \
        ctx.esp += 4 + (words) * 4; \
        ctx.eax = match::failure; \
        match::function(ctx, base, args); \
    }

MATCH_HOOK(0038785D, 8, SessionCreate)
MATCH_HOOK(0038786C, 10, SessionUpdate)
MATCH_HOOK(003878A7, 4, SessionDelete)
MATCH_HOOK(0038789C, 3, SessionGetInfo)
MATCH_HOOK(00387908, 3, SearchBufferSize)
MATCH_HOOK(003878E3, 7, MatchSearch)
MATCH_HOOK(003878F2, 3, MatchSearchGetResults)
MATCH_HOOK(003878FD, 4, MatchSearchParse)
#undef MATCH_HOOK

#define LIVE_FRIEND(address, function, fallback) \
    X86_EXTERN_FUNC(__imp__sub_##address); \
    X86_FUNC(sub_##address) { \
        if (fallback) return __imp__sub_##address(ctx, base); \
        roster::function(ctx, base); \
    }
LIVE_FRIEND(0038794D, Start, !logon.connected)
LIVE_FRIEND(00387A2E, StartMute, !logon.connected || !roster::pool)
LIVE_FRIEND(00387958, Enumerate, !logon.connected || !roster::pool || X86_MEM32(ctx.esp + 4))
LIVE_FRIEND(00387963, Close, !roster::Owns(X86_MEM32(ctx.esp + 4)))
LIVE_FRIEND(0038796E, List, !logon.connected || X86_MEM32(ctx.esp) != 0x1620E8)
LIVE_FRIEND(0038798F, Request, !logon.connected)
LIVE_FRIEND(00387984, Remove, !logon.connected)
LIVE_FRIEND(003879F3, Answer, !logon.connected)
LIVE_FRIEND(00387A1F, MuteList, !logon.connected || X86_MEM32(ctx.esp) != 0x16219F)
#undef LIVE_FRIEND

void WatchRoundResult();  // mouse.cpp

// After sign-out there is no SDK statistics object to call.
#define LIVE_STAT(address, words, expression) \
    X86_FUNC(sub_##address) { \
        ctx.eax = logon.connected ? (expression) : 0x80150005; \
        ctx.esp += 4 * (words + 1); \
    }
LIVE_STAT(00387AAD, 4, stats::Personal(base, ctx.esp + 4, true, WatchRoundResult))
LIVE_STAT(00387AB8, 4, stats::Personal(base, ctx.esp + 4, false))
LIVE_STAT(00387AC3, 5, stats::Details(base, ctx.esp + 4))
LIVE_STAT(00387AD2, 8, stats::Board(base, ctx.esp + 4))
LIVE_STAT(00387AE1, 9, stats::Results(base, ctx.esp + 4))
#undef LIVE_STAT

X86_EXTERN_FUNC(__imp__sub_003A1C75);
X86_FUNC(sub_003A1C75) {
    // The third lookup runs after joining. A missing completion leaves the
    // match manager in its error state and prevents searches after leaving.
    const auto caller = X86_MEM32(ctx.esp);
    if (!logon.active || !logon.connected ||
        (caller != 0x16113C && caller != 0x161206 && caller != 0x16323B))
        return __imp__sub_003A1C75(ctx, base);
    match::DirectoryQos(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_003A1C91);
X86_FUNC(sub_003A1C91) {
    if (!match::directoryQos || X86_MEM32(ctx.esp + 4) != match::directoryQos)
        return __imp__sub_003A1C91(ctx, base);
    ctx.esp += 8;
    ctx.eax = 0;
}
