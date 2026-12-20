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
#include "live.h"
#include "kernel/memory.h"
#include "kernel/kernel.h"
#include <vector>
#include "core/log.h"
#include "xdk/hle.h"
#include "xdk/live_relay.h"

// FIX (2026-12-11, first boot): D3DDevice_SetDepthClipPlanes (Near, Far, Flags; stdcall, ret 0xC) at 0x45E020, not
// named by the symbol scan, so the original ran: it writes NV097_SET_CLIP_MIN / MAX into the push buffer through the
// device's push state (+0x794), which the runtime's device does not have, and read guest 4 (crash at 5 s, under
// 0x45D9A0). Its first call (0x3400C9) asks for the default fixed function planes (Flags 4, far 16777215), what the
// renderer does anyway (d3d12.cpp DrawWRange: the projection's range). Other flags are logged, not applied: a
// program's clip range (Flags 1) would need the SDK (d3d8.cpp SetSimple kMClipMin / kMClipMax).
X86_FUNC(sub_0045E020) {
    uint32_t flags = X86_MEM32(ctx.esp + 12);
    static std::atomic<int> told{0};
    if (flags != 4 && told++ < 8)
        LOGR("rs3ba: SetDepthClipPlanes near %g far %g flags %u (not applied)", X86_MEMF32(ctx.esp + 4),
             X86_MEMF32(ctx.esp + 8), flags);
    ctx.eax = 0;
    ctx.esp += 16;  // ret 0xC
}

// FIX (2026-12-11, first boot; Rainbow Six 3's, hooks.cpp there): movies at their own rate. Black Arrow has no
// BinkWait either: the SDK's Bink hook called guest address 0 (crash at 6.7 s from 0x337D24), so BinkDoFrame is 0 in
// config\game.toml and a host clock paces them here. BinkDoFrame 0x446290 (RS3 0x4098F0, the same 1024+ bytes) and
// BinkNextFrame 0x4468A0 (RS3 0x409F00), both stdcall with one argument, called in turn (0x337D24, 0x337D56). A frame
// is decoded and advanced only once the movie's frame time (Bink header +0x14 FrameRate, +0x18 FrameRateDiv) has
// passed; otherwise both are skipped and the last decoded frame is shown again.
namespace {
std::mutex g_bink_lock;
struct BinkPace {
    std::chrono::steady_clock::time_point next;
    bool held = false;
    uint32_t frame = 0;
};
std::unordered_map<uint32_t, BinkPace> g_bink;
}  // namespace

X86_EXTERN_FUNC(__imp__sub_00446290);
X86_FUNC(sub_00446290) {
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
            LOGR("rs3ba: movie 0x%08X: %ux%u, %u frames, rate %u / %u, frame %u", bink, X86_MEM32(bink),
                 X86_MEM32(bink + 4), X86_MEM32(bink + 8), rate, div, frame);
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
    __imp__sub_00446290(ctx, base);
}

X86_EXTERN_FUNC(__imp__sub_004468A0);
X86_FUNC(sub_004468A0) {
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
    __imp__sub_004468A0(ctx, base);
}

// FIX (2026-12-11; Rainbow Six 3's, hooks.cpp there): the automatic "Xbox Live sign in" screen (user: as RS3's
// first boot). The same code as RS3's: after the Live check fails (XONLINE_E_NOT_INITIALIZED) and the cable test,
// 0x17E215 (RS3 0xD3E15) answers 1 when system setting 0x11 has no 0x04 flag, and the sign-in screen opens. To that
// one caller (return address 0x3C7C43, RS3 0x352AC7) it answers 2, as with the flag set: straight to the menu, the
// way a console with no Live goes. Its other caller (0x197C10) gets the real answer.
X86_EXTERN_FUNC(__imp__sub_0017E215);
X86_FUNC(sub_0017E215) {
    if (!blackarrow::LiveEnabled() && X86_MEM32(ctx.esp) == 0x3C7C43) {
        static std::atomic<int> n{0};
        if (n++ < 3) LOGR("rs3ba: Xbox Live sign-in screen skipped");
        ctx.eax = 2;
        ctx.esp += 4;
        return;
    }
    __imp__sub_0017E215(ctx, base);
}

// Skip Intros (2026-12-12; Rainbow Six 3's, hooks.cpp there). Measured (a log of the player's calls): the boot plays
// cases 0 (Ubisoft logo) and 1 (Red Storm logo) from 0x21F162 and 0x21F178 (returns 0x21F168, 0x21F17E) and case 2
// (the intro, return 0x21F4BC), all through the movie player 0x2AB470 (RS3 0x231640; thiscall (case, 0, 0),
// ret 0xC, slot 0xFC of [0x5A7D4C]). The hook does not call the player for them. RS3's flags, the same here (the
// skip check 0x2ABF0F, RS3 0x2320DD): case 0 sets [0x5D442C] (RS3 0x50B194) = 1; [0x5A6E40] (RS3 0x4DECA0) starts 1,
// cleared by the boot's prefetch, so cleared here for case 2 or later movies refuse skips. Unlike RS3, the boot sets
// [0x5A6E4C] (RS3 0x4DECAC, it pauses the prefetch's file copy) = 1 itself after case 1 (0x21F18C), and the intro's
// end clears it (0x2AC16B): skipping the intro clears it here (left set, RS3's training froze).
X86_EXTERN_FUNC(__imp__sub_002AB470);
X86_FUNC(sub_002AB470) {
    uint32_t from = X86_MEM32(ctx.esp), which = X86_MEM32(ctx.esp + 4);
    bool boot = (from == 0x21F168 && which == 0) || (from == 0x21F17E && which == 1) || (from == 0x21F4BC && which == 2);
    if (!boot || !app::Get().skip_intros) return __imp__sub_002AB470(ctx, base);
    if (which == 0) X86_MEM32(0x5D442C) = 1;
    if (which == 2) {
        X86_MEM32(0x5A6E40) = 0;
        X86_MEM32(0x5A6E4C) = 0;
    }
    LOGR("rs3ba: intro movie %u skipped", which);
    ctx.esp += 16;  // return address and three arguments
}

// a guest string at p as text: UTF-16 (Unreal's TCHAR on the Xbox) when its second byte is 0, else 8 bit
namespace {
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

// Kept from Rainbow Six 3 (cheap, names every fatal error): 0x16680 (RS3 0x16CB0) is Unreal's critical error handler
// (FOutputDeviceError::Serialize: sets GIsCriticalError, then loops forever). Logs the message and who raised it.
X86_EXTERN_FUNC(__imp__sub_00016680);
X86_FUNC(sub_00016680) {
    uint32_t sp = ctx.esp;
    LOGR("rs3ba: critical error: \"%s\"", GuestText(base, X86_MEM32(sp + 4)).c_str());
    LOGR("rs3ba: critical error arg 2: 0x%08X \"%s\"", X86_MEM32(sp + 8), GuestText(base, X86_MEM32(sp + 8)).c_str());
    std::string who;
    for (int i = 0, n = 0; i < 96 && n < 10; i++) {
        uint32_t v = X86_MEM32(sp + i * 4);
        if (v < 0x11000 || v >= 0x3FCD24) continue;  // the .text section
        char b[12];
        std::snprintf(b, sizeof b, " %06X", v);
        who += b;
        n++;
    }
    LOGR("rs3ba: critical error, code addresses on the stack:%s", who.c_str());
    __imp__sub_00016680(ctx, base);
}

// The allocator's Realloc (GMalloc [0x585CEC] = 0x58A288, vtable 0x509F0C +4: 0x161D0, thiscall (ptr, size, tag), ret
// 0xC) finds a block's pool by [this + (ptr >> 24) * 4 + 0x278], a table it fills for the memory it gets itself
// (NtAllocateVirtualMemory). Saving in a mission (2026-12-13) crashed there: the array grown by 0x26590 from 0x367496
// (the save's object walk) held 0x839BD000, contiguous memory the allocator never gave, its table entry empty (read at
// 0x1370). DIAGNOSTIC and a way through: such a block is logged (caller, size, stack) and moved into a new block from
// the allocator's Malloc (0x15E90, (size, tag), ret 8), its first size bytes copied; the old block is left alone
X86_EXTERN_FUNC(__imp__sub_000161D0);
X86_EXTERN_FUNC(sub_00015E90);
X86_FUNC(sub_000161D0) {
    uint32_t self = ctx.ecx, from = X86_MEM32(ctx.esp), ptr = X86_MEM32(ctx.esp + 4), size = X86_MEM32(ctx.esp + 8),
             tag = X86_MEM32(ctx.esp + 12);
    if (!ptr || X86_MEM32(self + (ptr >> 24) * 4 + 0x278)) return __imp__sub_000161D0(ctx, base);
    static int lines = 0;
    if (lines++ < 40) {
        char stack[160];
        int n = 0;
        for (uint32_t at = 16; at < 16 + 4 * 12; at += 4) n += snprintf(stack + n, sizeof stack - n, " %08X", X86_MEM32(ctx.esp + at));
        LOGR("rs3ba: realloc of %08X (not the allocator's) to %u bytes from %08X, esi %08X ebx %08X edi %08X; stack:%s", ptr,
             size, from, ctx.esi, ctx.ebx, ctx.edi, stack);
    }
    uint32_t moved = 0;
    if (size) {
        ctx.esp += 16;  // this call's return address and arguments
        X86_PUSH32(tag);
        X86_PUSH32(size);
        X86_PUSH32(0);  // its return address, popped by its ret 8
        ctx.ecx = self;
        sub_00015E90(ctx, base);
        moved = ctx.eax;
        uint32_t end = (ptr & 0xFC000000u) + 0x04000000u;  // the copy stays in the block's 64 MB view
        if (moved) std::memcpy(base + moved, base + ptr, std::min<uint64_t>(size, end - ptr));
        ctx.eax = moved;
        return;
    }
    ctx.eax = 0;
    ctx.esp += 16;
}

// Winsock has no Xbox QoS service. Acknowledge both ends of the listener's
// lifetime. Failure at startup aborts hosting. Failure at shutdown branches
// past closesocket at 0x24B4B9, leaving the previous match bound to UDP 1000.
X86_EXTERN_FUNC(__imp__sub_0043105E);
X86_FUNC(sub_0043105E) {
    const uint32_t caller = X86_MEM32(ctx.esp);
    if ((app::kGame.network_link || blackarrow::LiveEnabled()) && (caller == 0x24BD32 || caller == 0x24B4AA)) {
        LOGR("System Link: %s", caller == 0x24BD32 ? "hosting without Xbox QoS probes" : "releasing listener");
        ctx.eax = 0;
        ctx.esp += 24;  // return address and five arguments
        return;
    }
    __imp__sub_0043105E(ctx, base);
}

// The pending level polls XNetGetConnectStatus before processing the next reply.
// The guest XNet object is absent under Winsock, so its fallback always reports
// LOST (3). A mapped peer is ready for UDP. Unreal still handles handshake timeouts.
X86_EXTERN_FUNC(__imp__sub_0043125F);
X86_FUNC(sub_0043125F) {
    if ((app::kGame.network_link || blackarrow::LiveEnabled()) && X86_MEM32(ctx.esp) == 0x24B44C && X86_MEM32(ctx.esp + 4)) {
        ctx.eax = 2;  // XNET_CONNECT_STATUS_CONNECTED
        ctx.esp += 8;
        return;
    }
    __imp__sub_0043125F(ctx, base);
}

// Returning to the match list can leave entries at +0xAC after the result
// buffer at +0x70 has gone away. The next poll reads null+8 at 0x1B3854.
// Use this routine's own failure return so its caller skips the result update.
X86_EXTERN_FUNC(__imp__sub_001B3800);
X86_FUNC(sub_001B3800) {
    if (app::kGame.network_link && X86_MEM32(ctx.esp) == 0x1B3932 &&
        !X86_MEM32(ctx.edi + 0x70) && int32_t(X86_MEM32(ctx.edi + 0xAC)) > 0) {
        static std::atomic<int> reported{0};
        if (reported++ < 3) LOGR("System Link: match list poll without a result buffer");
        ctx.eax = 0x80004005;
        ctx.esp += 4;
        return;
    }
    __imp__sub_001B3800(ctx, base);
}

namespace {
// The game polls a single logon task on the game thread. Only the guest
// address is passed to the title. Other online tasks still use the SDK.
struct Logon {
    uint32_t handle = 0;
    bool active = false;
    bool connected = false;
    live::Config account;
    uint32_t selected_user = 0;
    uint32_t services[16]{};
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

// The dedicated host has no local player controller. With no menu on
// the stack, four spectator controls in the title read controller+0x44C
// unconditionally. Ignore those presses until a controller exists.
X86_EXTERN_FUNC(__imp__sub_00204EE0);
X86_FUNC(sub_00204EE0) {
    auto key = X86_MEM32(ctx.esp + 4);
    if (X86_MEM32(ctx.esp + 8) == 1 && (key == 0xC8 || key == 0xC9 || key == 0xCE || key == 0xCF)) {
        auto pages = X86_MEM32(0x5A7E3C);
        auto depth = pages ? X86_MEM32(pages + 0x10) : 0;
        auto stack = int32_t(depth) > 0 ? X86_MEM32(pages + 4) : 0;
        if (!stack || !X86_MEM32(stack + 8 * (depth - 1))) {
            auto engine = X86_MEM32(0x5A7D4C);
            auto client = engine ? X86_MEM32(engine + 0x44) : 0;
            auto players = client ? X86_MEM32(client + 0x30) : 0;
            auto player = players ? X86_MEM32(players) : 0;
            if (!player || !X86_MEM32(player + 0x34)) {
                ctx.eax = 0;
                ctx.esp += 16;
                return;
            }
        }
    }
    __imp__sub_00204EE0(ctx, base);
}

// Black Arrow's XOnline matchmaking tasks. Only the game thread touches
// guest records. The HTTP workers receive value copies without guest pointers.
namespace {
namespace match {
constexpr uint32_t failure = 0x80004005;
constexpr unsigned maxResults = 30;
#pragma pack(push, 1)
struct Listing {
    uint32_t slots[4];
    uint32_t attributes[18];
    char label[66];
};
struct Result {
    uint64_t id;
    Listing listing;
    char tag[34];
};
#pragma pack(pop)
static_assert(sizeof(Result) == 196);

enum class Operation { Create, Update, Delete, Search };
struct Task {
    Operation op{};
    std::future<live::MatchReply> request;
    std::string reply;
    uint32_t status = 0;
    bool active = false;
};
Task tasks[4];
uint32_t pool = 0;
uint64_t hosted = 0;
std::chrono::steady_clock::time_point nextBeat;
constexpr unsigned stride = 16;
constexpr unsigned table = sizeof(tasks) / sizeof(Task) * stride;
constexpr unsigned record = 0x54;
constexpr unsigned results = table + maxResults * 4;

Task* Find(uint32_t handle) {
    auto offset = handle - pool;
    if (!pool || offset >= table || offset % stride) return nullptr;
    auto& t = tasks[offset / stride];
    return t.active ? &t : nullptr;
}

std::string Bytes(const void* p, size_t n) {
    return {static_cast<const char*>(p), n};
}

uint32_t Start(uint8_t* base, uint32_t out, Operation op, std::wstring action, std::string payload) {
    if (!out || live::Current().phase != live::Phase::SignedIn) return failure;
    if (!pool) pool = mem::AllocSystem(results + record * maxResults);
    if (!pool) return failure;
    // The native search uses a single guest pointer table.
    if (op == Operation::Search)
        for (auto& t : tasks)
            if (t.active && t.op == op) return failure;
    for (auto& t : tasks) {
        if (t.active) continue;
        t = {};
        t.active = true;
        t.op = op;
        t.request = live::MatchRequest(action, std::move(payload));
        X86_MEM32(out) = pool + uint32_t(&t - tasks) * stride;
        LOGR("Live match: %ls requested", action.c_str());
        return 0;
    }
    return failure;
}

uint32_t Poll(Task& t) {
    if (t.status) return t.status;
    if (live::Current().phase != live::Phase::SignedIn) return failure;
    if (t.request.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return 0;
    auto response = t.request.get();
    t.status = failure;
    auto size = response.data.size();
    if (response.status == 200) {
        if (t.op == Operation::Search) {
            if (size % sizeof(Result) == 0 && size <= maxResults * sizeof(Result)) t.status = 1;
        } else if (t.op == Operation::Delete) {
            if (!size) t.status = 1;
        } else if (size == 8) {
            std::memcpy(&hosted, response.data.data(), 8);
            if (t.op == Operation::Create) xnet::HostLive(hosted);
            app::DedicatedPulse(true);
            nextBeat = std::chrono::steady_clock::now() + std::chrono::seconds(25);
            t.status = 1;
        }
    }
    if (t.status == 1) t.reply = std::move(response.data);
    if (t.op == Operation::Search)
        LOGR("Live match: search HTTP %u, %zu results", response.status, size / sizeof(Result));
    else
        LOGR("Live match: session HTTP %u", response.status);
    return t.status;
}

void Heartbeat() {
    using namespace std::chrono;
    static std::future<live::MatchReply> pending;
    static uint64_t pendingRoom = 0;
    if (app::Supervised()) {
        // This runs on the title thread, independently of the HTTP workers.
        app::DedicatedPulse(false);
        if (pending.valid() && pending.wait_for(seconds(0)) == std::future_status::ready) {
            auto result = pending.get();
            if (hosted && hosted == pendingRoom && result.status == 200) app::DedicatedPulse(true);
        }
    }
    if (!hosted || steady_clock::now() < nextBeat) return;
    nextBeat = steady_clock::now() + seconds(25);
    auto request = live::MatchRequest(L"heartbeat", Bytes(&hosted, 8));
    if (app::Supervised()) {
        pendingRoom = hosted;
        pending = std::move(request);
    }
}

uint32_t Publish(uint8_t* base, uint32_t args, bool update) {
    auto slots = args + (update ? 8 : 0);
    auto attrs = X86_MEM32(slots + 20);
    if (!attrs || X86_MEM32(slots + 16) != 18) return failure;
    Listing listing{};
    std::memcpy(listing.slots, base + slots, 16);
    for (unsigned i = 0; i < 18; ++i) {
        auto a = attrs + i * 16;
        auto type = X86_MEM32(a) & 0xf00000;
        auto value = X86_MEM32(a + 8);
        if (!type) listing.attributes[i] = value;
        else if (type == 0x200000 && value && X86_MEM32(a + 12) == 1)
            listing.attributes[i] = base[value];
        else if (i == 11 && value && type == 0x100000) {
            for (unsigned j = 0; j < 64 && X86_MEM16(value + j); j += 2)
                std::memcpy(listing.label + j, base + value + j, 2);
        }
    }
    std::string data = update ? Bytes(base + args, 8) : "";
    data += Bytes(&listing, sizeof listing);
    return Start(base, X86_MEM32(slots + 28), update ? Operation::Update : Operation::Create,
                 update ? L"update" : L"create", std::move(data));
}

// Procedure 3 returns a packed 192-byte block, including a two-byte
// length before each single-byte binary field.
void Parse(uint8_t* dest, const Result& r) {
    std::memcpy(dest, r.tag, 34);
    std::memcpy(dest + 34, r.listing.label, 66);
    dest[32] = dest[33] = dest[98] = dest[99] = 0;
    dest += 100;
    for (int i : {1, 2, 5, 3, 4, 6, 7, 8, 9, 10, 13, 12, 15, 16}) {
        uint64_t value = r.listing.attributes[i];
        if (i == 3 || i == 4 || i == 12 || i == 16) {
            *dest++ = 1;
            *dest++ = 0;
            *dest++ = uint8_t(value);
        } else {
            std::memcpy(dest, &value, 8);
            dest += 8;
        }
    }
}
} // namespace match
} // namespace

#define MATCH_HOOK(address, words) \
    X86_EXTERN_FUNC(__imp__sub_##address); \
    X86_FUNC(sub_##address) { \
        if (!logon.active || !logon.connected) return __imp__sub_##address(ctx, base); \
        uint32_t args = ctx.esp + 4; \
        ctx.esp += 4 + (words) * 4; \
        ctx.eax = match::failure;

MATCH_HOOK(004027BD, 8) // SessionCreate
    ctx.eax = match::Publish(base, args, false);
}
MATCH_HOOK(004027CC, 10) // SessionUpdate
    ctx.eax = match::Publish(base, args, true);
}
MATCH_HOOK(00402807, 4) // SessionDelete
    xnet::StopLive();
    match::hosted = 0;
    ctx.eax = match::Start(base, X86_MEM32(args + 12), match::Operation::Delete,
                           L"delete", match::Bytes(base + args, 8));
}
MATCH_HOOK(004027FC, 3) // SessionGetInfo
    auto t = match::Find(X86_MEM32(args));
    if (!t || t->reply.size() != 8 || !X86_MEM32(args + 4) || !X86_MEM32(args + 8)) return;
    std::memcpy(base + X86_MEM32(args + 4), t->reply.data(), 8);
    // Relay credentials remain outside guest memory.
    std::memset(base + X86_MEM32(args + 8), 0, 16);
    ctx.eax = 0;
}
MATCH_HOOK(00402868, 3) // Search result buffer sizing
    ctx.eax = X86_MEM32(args) * 512;
}
MATCH_HOOK(00402843, 7) // MatchSearch
    if (X86_MEM32(args) != 3 || X86_MEM32(args + 8) != 9) return;
    uint32_t filters[9];
    auto p = X86_MEM32(args + 12);
    for (auto& f : filters) {
        f = X86_MEM32(p) == 0xf00000 ? UINT32_MAX : X86_MEM32(p + 8);
        p += 16;
    }
    ctx.eax = match::Start(base, X86_MEM32(args + 24), match::Operation::Search,
                           L"search", match::Bytes(filters, sizeof filters));
}
MATCH_HOOK(00402852, 3) // MatchSearchGetResults
    auto t = match::Find(X86_MEM32(args));
    if (!t || t->op != match::Operation::Search || t->status != 1) return;
    auto count = uint32_t(t->reply.size() / sizeof(match::Result));
    X86_MEM32(X86_MEM32(args + 4)) = match::pool + match::table;
    X86_MEM32(X86_MEM32(args + 8)) = count;
    for (uint32_t i = 0; i < count; ++i) {
        auto ptr = match::pool + match::results + i * match::record;
        X86_MEM32(match::pool + match::table + i * 4) = ptr;
        std::memset(base + ptr, 0, match::record);
        X86_MEM32(ptr) = match::record;
        auto row = t->reply.data() + i * sizeof(match::Result);
        std::memcpy(base + ptr + 4, row, 8);
        uint64_t sid;
        std::memcpy(&sid, row, sizeof sid);
        X86_MEM32(ptr + 0x0C) = xnet::LiveListing(sid, i);
        std::memcpy(base + ptr + 0x40, row + 8, 16);
    }
    ctx.eax = 0;
}
MATCH_HOOK(0040285D, 4) // MatchSearchParse
    auto offset = X86_MEM32(args) - match::pool - match::results;
    if (offset % match::record || X86_MEM32(args + 4) != 16) return;
    auto index = offset / match::record;
    for (auto& t : match::tasks) {
        if (!t.active || t.op != match::Operation::Search || index >= t.reply.size() / sizeof(match::Result)) continue;
        match::Result row;
        std::memcpy(&row, t.reply.data() + index * sizeof row, sizeof row);
        match::Parse(base + X86_MEM32(args + 12), row);
        ctx.eax = 0;
        return;
    }
}
#undef MATCH_HOOK

// XOnlineGetUsers, sixteen 0x70-byte records and a separate count.
X86_EXTERN_FUNC(__imp__sub_00402756);
X86_FUNC(sub_00402756) {
    auto s = live::Current();
    if (!s.config.enabled || X86_MEM32(ctx.esp) != 0x1984B1)
        return __imp__sub_00402756(ctx, base);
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
X86_EXTERN_FUNC(__imp__sub_00402761);
X86_FUNC(sub_00402761) {
    auto s = live::Current();
    if (!s.config.enabled || X86_MEM32(ctx.esp) != 0x1987B2)
        return __imp__sub_00402761(ctx, base);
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
        LOGR("Live: selected account changed, reopen sign-in");
        return;
    }
    // Save the requested service IDs for the title's quick-reboot record.
    // Only user records and service numbers cross the process boundary.
    std::memset(logon.services, 0, sizeof logon.services);
    unsigned used = 0;
    if (services && count <= 16) {
        for (unsigned i = 0; i < count; ++i) {
            auto service = X86_MEM32(services + 4 * i);
            if (service > 1 && service != 14) logon.services[used++] = service;
        }
    }
    logon.account = s.config;
    logon.active = true;
    logon.connected = false;
    X86_MEM32(out) = logon.handle;
    live::SignIn(false);
    LOGR("Live: logon requested");
    ctx.eax = 0;
}

// Black Arrow allocates the native 100-entry friends array itself (0x1914BC).
// Give its two background services and list enumerator distinct task handles.
namespace roster {
uint32_t pool = 0;
bool closing = false;
std::future<live::MatchReply> fetch, change;
std::chrono::steady_clock::time_point refresh;
std::string rows;
bool Owns(uint32_t handle) {
    return pool && (handle == pool || handle == pool + 4 || handle == pool + 8);
}
uint32_t Poll(uint32_t handle, uint32_t caller) {
    if (caller == 0x1913A2 || caller == 0x191413) return 0x1500F2;
    if (handle != pool + 8) return 0;
    if (closing) return 0x1500F0;
    using namespace std::chrono;
    if (change.valid()) {
        if (change.wait_for(seconds(0)) != std::future_status::ready) return 0;
        auto result = change.get();
        if (result.status != 200) LOGR("Live friends: change failed (%u)", result.status);
        refresh = {};
    }
    if (!fetch.valid()) {
        if (steady_clock::now() < refresh) return 0;
        fetch = live::CommunityRequest(L"roster", {});
        return 0;
    }
    if (fetch.wait_for(seconds(0)) != std::future_status::ready) return 0;
    auto r = fetch.get();
    refresh = steady_clock::now() + seconds(10);
    if (r.status != 200 || r.data.size() % 28 || r.data.size() > 2800) {
        LOGR("Live friends: listing failed (%u)", r.status);
        rows.clear();
    } else rows = std::move(r.data);
    return 0x1500F1;
}
uint32_t Change(const wchar_t* action, uint64_t uid) {
    if (!uid || change.valid()) return 0x80152008;
    fetch = {};
    change = live::CommunityRequest(action, std::to_string(uid));
    return 0;
}
} // namespace roster

X86_EXTERN_FUNC(__imp__sub_004028F0);
X86_FUNC(sub_004028F0) {
    if (!logon.connected) return __imp__sub_004028F0(ctx, base);
    if (!roster::pool) roster::pool = mem::AllocSystem(16);
    roster::rows.clear();
    roster::fetch = {};
    roster::change = {};
    ctx.eax = kLogonFailed;
    if (roster::pool) {
        X86_MEM32(X86_MEM32(ctx.esp + 8)) = roster::pool;
        ctx.eax = 0;
    }
    ctx.esp += 12;
}

X86_EXTERN_FUNC(__imp__sub_00402984);
X86_FUNC(sub_00402984) {
    if (!logon.connected || !roster::pool) return __imp__sub_00402984(ctx, base);
    X86_MEM32(X86_MEM32(ctx.esp + 8)) = roster::pool + 4;
    ctx.eax = 0;
    ctx.esp += 12;
}

X86_EXTERN_FUNC(__imp__sub_004028FB);
X86_FUNC(sub_004028FB) {
    if (!logon.connected || !roster::pool || X86_MEM32(ctx.esp + 4)) return __imp__sub_004028FB(ctx, base);
    X86_MEM32(X86_MEM32(ctx.esp + 12)) = roster::pool + 8;
    roster::closing = false;
    roster::refresh = {};
    ctx.eax = 0;
    ctx.esp += 16;
}

X86_EXTERN_FUNC(__imp__sub_00402906);
X86_FUNC(sub_00402906) {
    if (!roster::Owns(X86_MEM32(ctx.esp + 4))) return __imp__sub_00402906(ctx, base);
    roster::closing = true;
    ctx.eax = 0;
    ctx.esp += 8;
}

X86_EXTERN_FUNC(__imp__sub_00402911);
X86_FUNC(sub_00402911) {
    if (!logon.connected || X86_MEM32(ctx.esp) != 0x1911F8) return __imp__sub_00402911(ctx, base);
    auto out = X86_MEM32(ctx.esp + 12);
    uint32_t count = std::min<uint32_t>(X86_MEM32(ctx.esp + 8), uint32_t(roster::rows.size() / 28));
    for (unsigned i = 0; out && i < count; ++i) {
        auto src = roster::rows.data() + 28 * i;
        auto dst = base + out + 0x56 * i;
        std::memset(dst, 0, 0x56);
        std::memcpy(dst, src, 8);
        std::memcpy(dst + 12, src + 8, 15);
        std::memcpy(dst + 28, src + 24, 4);
    }
    ctx.eax = out ? count : 0;
    ctx.esp += 16;
}

X86_EXTERN_FUNC(__imp__sub_00402932);
X86_FUNC(sub_00402932) {
    if (!logon.connected) return __imp__sub_00402932(ctx, base);
    ctx.eax = roster::Change(L"request-id", X86_MEM64(ctx.esp + 8));
    ctx.esp += 20;
}

X86_EXTERN_FUNC(__imp__sub_00402927);
X86_FUNC(sub_00402927) {
    if (!logon.connected) return __imp__sub_00402927(ctx, base);
    ctx.eax = roster::Change(L"remove-id", X86_MEM64(X86_MEM32(ctx.esp + 8)));
    ctx.esp += 12;
}

X86_EXTERN_FUNC(__imp__sub_00402954);
X86_FUNC(sub_00402954) {
    if (!logon.connected) return __imp__sub_00402954(ctx, base);
    ctx.eax = roster::Change(X86_MEM32(ctx.esp + 12) == 1 ? L"accept-id" : L"remove-id", X86_MEM64(X86_MEM32(ctx.esp + 8)));
    ctx.esp += 16;
}

// The friends manager also asks for a mute list before allowing enumeration.
// There is no voice service yet. Return an empty list for this sign-in call.
X86_EXTERN_FUNC(__imp__sub_00402975);
X86_FUNC(sub_00402975) {
    if (!logon.connected || X86_MEM32(ctx.esp) != 0x1912AF) return __imp__sub_00402975(ctx, base);
    X86_MEM32(X86_MEM32(ctx.esp + 16)) = 0;
    X86_MEM32(X86_MEM32(ctx.esp + 24)) = 0;
    ctx.eax = 0;
    ctx.esp += 28;
}

// XOnlineStat tasks. Only the game thread accesses guest pointers. The
// service receives packed numbers and IDs, never guest addresses.
namespace stats {
struct Task {
    std::future<live::MatchReply> pending;
    std::string data;
    uint32_t result = 0, count = 0, columns = 0;
};
Task tasks[5]; // statistics read, write, teams, members and calendar
uint32_t pool = 0;
Task* Find(uint32_t h) {
    if (!pool || (h != pool && h != pool + 4 && h != pool + 8 && h != pool + 12 && h != pool + 16)) return nullptr;
    return &tasks[(h - pool) / 4];
}

bool Buffer(uint32_t addr, size_t size) {
    if (!size || addr < 0x10000 || size > 8192 || addr > UINT32_MAX - size) return false;
    for (size_t i = 0; i < size; i += 4096)
        if (!mem::IsCommitted(addr + uint32_t(i))) return false;
    return mem::IsCommitted(addr + uint32_t(size - 1));
}

uint32_t Begin(uint8_t* base, uint32_t out, const wchar_t* name, std::string payload,
               uint32_t count, uint32_t columns, unsigned slot = 0) {
    if (!pool) pool = mem::AllocSystem(20);
    if (!pool || !Buffer(out, 4) || payload.size() > 8128) return kLogonFailed;
    Task& t = tasks[slot];
    if (t.pending.valid()) return kLogonFailed;
    t = {};
    t.pending = live::CommunityRequest(name, std::move(payload));
    t.count = count;
    t.columns = columns;
    X86_MEM32(out) = pool + slot * 4;
    return 0;
}

uint32_t Poll(Task& t) {
    if (!t.pending.valid()) return t.result;
    if (t.pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return 0;
    auto reply = t.pending.get();
    if (reply.status == 200) {
        t.data = std::move(reply.data);
        return t.result = 0x1500F0;
    }
    LOGR("Live statistics: request failed (%u)", reply.status);
    return t.result = reply.status == 404 ? 0x80159003 : kLogonFailed;
}

uint32_t Personal(uint8_t* base, uint32_t args, bool writing) {
    auto n = X86_MEM32(args), item = X86_MEM32(args + 4);
    if (!n || n > 32 || !Buffer(item, n * 24)) return kLogonFailed;
    std::string body;
    unsigned total = 0;
    bool adversarial = false;
    for (unsigned i = 0; i < n; ++i, item += 24) {
        if (X86_MEM32(item + 12) == 4) adversarial = true;
        auto fields = X86_MEM32(item + 20), count = X86_MEM32(item + 16);
        if (!count || count > 64 || !Buffer(fields, count * 16)) return kLogonFailed;
        total += count;
        if (total > 512) return kLogonFailed;
        body.append((char*)base + item, 8);
        body.append((char*)base + item + 12, 8);
        for (unsigned j = 0; j < count; ++j, fields += 16) {
            body.append((char*)base + fields, 2);
            if (!writing) continue;
            auto type = X86_MEM32(fields + 4);
            if (type < 1 || type > 3) return kLogonFailed;
            body.append(2, 0);
            // The guest union holds an int32, int64 or double. Only int32 has padding.
            body.append((char*)base + fields + 4, type == 1 ? 8 : 12);
            if (type == 1) body.append(4, 0);
        }
    }
    if (writing && adversarial) blackarrow::WatchRoundResult();
    if (writing) LOGR("Live statistics: submitting %u views, %u fields", n, total);
    return Begin(base, X86_MEM32(args + 12), writing ? L"stat-write" : L"stat-read",
                 std::move(body), n, total, writing);
}

uint32_t Details(uint8_t* base, uint32_t args) {
    auto t = Find(X86_MEM32(args));
    auto n = X86_MEM32(args + 4), item = X86_MEM32(args + 8);
    if (!t || t->result != 0x1500F0 || t->count != n || !Buffer(item, n * 24) ||
        t->data.size() != t->columns * 16) return kLogonFailed;
    size_t offset = 0;
    for (unsigned i = 0; i < n; ++i, item += 24) {
        auto fields = X86_MEM32(item + 20), count = X86_MEM32(item + 16);
        if (count > 64 || !Buffer(fields, count * 16) || offset + count * 16 > t->data.size()) return kLogonFailed;
        std::memcpy(base + fields, t->data.data() + offset, count * 16);
        offset += count * 16;
    }
    return 0;
}

uint32_t Board(uint8_t* base, uint32_t args) {
    auto anchor = X86_MEM32(args), count = X86_MEM32(args + 8);
    auto n = X86_MEM32(args + 16), cols = X86_MEM32(args + 20);
    if (!count || count > 20 || n > 20 || !Buffer(cols, n * 2) || (anchor && !Buffer(anchor, 8)))
        return kLogonFailed;
    std::string payload(8, 0);
    if (anchor) std::memcpy(payload.data(), base + anchor, 8);
    payload.append((char*)base + args + 4, 16);
    payload.append((char*)base + cols, n * 2);
    return Begin(base, X86_MEM32(args + 28), L"board", std::move(payload), count, n);
}

uint32_t Results(uint8_t* base, uint32_t args) {
    auto t = Find(X86_MEM32(args));
    auto n = X86_MEM32(args + 4), rows = X86_MEM32(args + 8), capacity = X86_MEM32(args + 12);
    auto fields = X86_MEM32(args + 16), total = X86_MEM32(args + 20), returned = X86_MEM32(args + 24);
    if (!t || t->result != 0x1500F0 || n != t->count || t->columns * n != capacity ||
        !Buffer(rows, n * 44) || !Buffer(fields, capacity * 16) || !Buffer(total, 4) ||
        !Buffer(returned, 4) || t->data.size() < 4) return kLogonFailed;
    auto stride = 24 + t->columns * 16;
    auto size = t->data.size() - 4;
    if (size % stride || size / stride > n) return kLogonFailed;
    auto p = t->data.data();
    std::memcpy(base + total, p, 4);
    X86_MEM32(returned) = uint32_t(size / stride);
    for (unsigned i = 0; i < size / stride; ++i) {
        auto src = p + 4 + stride * i;
        auto dst = base + rows + 44 * i;
        std::memset(dst, 0, 44);
        std::memcpy(dst, src, 8);
        if (uint8_t(src[7]) == 0xFE) {
            // Squad rows use the same 32-byte slot for a UTF-16 name.
            for (int j = 0; j < 15; ++j) dst[12 + j * 2] = src[8 + j];
        } else std::memcpy(dst + 12, src + 8, 15);
        std::memcpy(base + fields + t->columns * 16 * i, src + 24, t->columns * 16);
    }
    return 0;
}
} // namespace stats

#define LIVE_STAT(address, words, expression) \
    X86_EXTERN_FUNC(__imp__sub_##address); \
    X86_FUNC(sub_##address) { \
        if (!logon.connected) return __imp__sub_##address(ctx, base); \
        ctx.eax = expression; \
        ctx.esp += 4 * (words + 1); \
    }
LIVE_STAT(00402A03, 4, stats::Personal(base, ctx.esp + 4, true))
LIVE_STAT(00402A0E, 4, stats::Personal(base, ctx.esp + 4, false))
LIVE_STAT(00402A19, 5, stats::Details(base, ctx.esp + 4))
LIVE_STAT(00402A28, 8, stats::Board(base, ctx.esp + 4))
LIVE_STAT(00402A37, 9, stats::Results(base, ctx.esp + 4))
#undef LIVE_STAT

// XOnlineMessageEnumerate returns an array of 125 fixed 64-byte summaries.
// Keep the text on the host until the native inbox opens that message.
namespace mail {
#pragma pack(push, 1)
struct Letter {
    uint64_t sender;
    char tag[16];
    uint32_t id, sent;
    char text[161];
};
#pragma pack(pop)
std::future<live::MatchReply> pending;
std::chrono::steady_clock::time_point next;
std::vector<Letter> letters;
std::future<live::MatchReply> players;
std::string recent;
uint64_t generation = 0;

void Update() {
    using namespace std::chrono;
    auto login = live::Current();
    if (generation != login.generation || login.phase != live::Phase::SignedIn) {
        generation = login.phase == live::Phase::SignedIn ? login.generation : 0;
        recent.clear();
        players = {};
        if (login.phase == live::Phase::SignedIn) players = live::CommunityRequest(L"recent", {});
        letters.clear();
        pending = {};
        next = {};
    }
    if (login.phase != live::Phase::SignedIn) return;
    if (players.valid() && players.wait_for(seconds(0)) == std::future_status::ready) {
        auto r = players.get();
        if (r.status == 200 && r.data.size() <= 24 * 30 && r.data.size() % 24 == 0) recent = std::move(r.data);
    }
    if (pending.valid()) {
        if (pending.wait_for(seconds(0)) != std::future_status::ready) return;
        auto r = pending.get();
        next = steady_clock::now() + seconds(15);
        if (r.status != 200 || r.data.size() > 25 * sizeof(Letter) || r.data.size() % sizeof(Letter)) return;
        letters.resize(r.data.size() / sizeof(Letter));
        if (!letters.empty()) std::memcpy(letters.data(), r.data.data(), r.data.size());
    } else if (steady_clock::now() >= next) {
        pending = live::CommunityRequest(L"mail", {});
    }
}

// The same modal and argument layout used by the title at 0x1D780B.
void Show(X86Context& ctx, uint8_t* base, const std::string& text) {
    static uint32_t scratch = mem::AllocSystem(1024);
    if (!scratch || !X86_MEM32(0x5A7E44)) return;
    auto saved = ctx;
    std::memset(base + scratch, 0, 1024);
    unsigned len = unsigned(std::min<size_t>(text.size(), 400));
    for (unsigned i = 0; i < len; ++i)
        X86_MEM16(scratch + 64 + i * 2) = uint8_t(text[i]);
    X86_MEM32(scratch) = scratch + 64;
    X86_MEM32(scratch + 4) = X86_MEM32(scratch + 8) = len + 1;
    ctx.ecx = scratch + 16;
    ctx.edx = scratch + 32;
    ctx.esi = X86_MEM32(0x5A7E44);
    kernel::CallGuest(ctx, 0x29E840, {0, scratch + 48, scratch, 2, 0, 0, 0, 0});
    ctx = saved;
}
} // namespace mail

X86_EXTERN_FUNC(__imp__sub_00103840);
X86_FUNC(sub_00103840) {
    if (!logon.connected) return __imp__sub_00103840(ctx, base);
    mail::Update();
    auto rows = X86_MEM32(ctx.esp + 8), count = X86_MEM32(ctx.esp + 12);
    ctx.eax = kLogonFailed;
    if (stats::Buffer(rows, 125 * 64) && stats::Buffer(count, 4)) {
        std::memset(base + rows, 0, 125 * 64);
        X86_MEM32(count) = uint32_t(mail::letters.size());
        for (const auto& letter : mail::letters) {
            X86_MEM64(rows) = letter.sender;
            base[rows + 12] = 1;
            X86_MEM64(rows + 24) = (uint64_t(letter.sent) + 11644473600ULL) * 10000000ULL;
            X86_MEM32(rows + 32) = letter.id;
            std::memcpy(base + rows + 48, letter.tag, 15);
            rows += 64;
        }
        ctx.eax = 0;
    }
    ctx.esp += 16;
}

X86_EXTERN_FUNC(__imp__sub_001E3E70);
X86_FUNC(sub_001E3E70) {
    if (logon.connected && X86_MEM32(ctx.esp) == 0x1E401B && mail::generation == live::Current().generation) {
        for (const auto& letter : mail::letters) {
            if (letter.id != ctx.eax) continue;
            mail::Show(ctx, base, std::string(letter.tag, strnlen(letter.tag, 15)) + "\n" +
                                  std::string(letter.text, strnlen(letter.text, 160)));
            ctx.eax = 0;
            ctx.esp += 8;
            return;
        }
    }
    __imp__sub_001E3E70(ctx, base);
}

// XOnlineTeamEnumerateByUser and its two result calls. Black Arrow reserves
// eight team IDs and a 0x6A2-byte detail record per team.
X86_EXTERN_FUNC(__imp__sub_0042A3A8);
X86_FUNC(sub_0042A3A8) {
    if (!logon.connected) return __imp__sub_0042A3A8(ctx, base);
    ctx.eax = stats::Begin(base, X86_MEM32(ctx.esp + 24), L"team-profile", "logo", 0, 0, 2);
    ctx.esp += 28;
}

// Original response header followed by optional tag, motto, description, URL and language.
static constexpr size_t kProfileSize = 40 + 9 + 3 * 256 + 1;
static bool HasTeam(const std::string& data) {
    return data.size() == 40 || data.size() == kProfileSize || data.size() == kProfileSize + 6;
}

X86_EXTERN_FUNC(__imp__sub_00428DEF);
X86_FUNC(sub_00428DEF) {
    auto task = stats::Find(X86_MEM32(ctx.esp + 4));
    if (!task || task != stats::tasks + 2) return __imp__sub_00428DEF(ctx, base);
    auto count = X86_MEM32(ctx.esp + 8), out = X86_MEM32(ctx.esp + 12);
    ctx.eax = kLogonFailed;
    if (stats::Buffer(count, 4) && X86_MEM32(count) && stats::Buffer(out, 12)) {
        X86_MEM32(count) = HasTeam(task->data);
        if (X86_MEM32(count)) {
            std::memcpy(base + out, task->data.data(), 8);
            X86_MEM32(out + 8) = 0;
        }
        ctx.eax = 0;
    }
    ctx.esp += 16;
}

static uint32_t TeamDetails(uint8_t* base, stats::Task* task, uint32_t out) {
    if (stats::Buffer(out, 0x6A2) && HasTeam(task->data)) {
        std::memset(base + out, 0, 0x6A2);
        std::memcpy(base + out, task->data.data(), 8);
        for (unsigned i = 0; i < 15; ++i) X86_MEM16(out + 12 + 2 * i) = uint8_t(task->data[8 + i]);
        if (task->data.size() >= kProfileSize) {
            auto profile = task->data.data() + 40;
            auto copy = [&](unsigned dest, unsigned src, unsigned capacity) {
                for (unsigned i = 0; i + 1 < capacity && profile[src + i]; ++i)
                    base[out + dest + i * 2] = uint8_t(profile[src + i]);
            };
            copy(0x22C, 9, 256);
            copy(0x2C, 265, 256);
            copy(0x42C, 521, 256);
            X86_MEM16(out + 0x62C) = 19;
            base[out + 0x62E] = uint8_t(profile[777]) <= 4 ? profile[777] : 0;
            copy(0x62F, 0, 5);
            // Five UTF-16 slots including the terminator, then three
            // shape/colour pairs. Never pass unchecked indices to the renderer.
            constexpr uint8_t limits[] = {11, 20, 21, 20, 60, 20};
            constexpr uint8_t defaults[] = {0, 6, 0, 18, 3, 5};
            for (unsigned i = 0; i < 6; ++i) {
                auto id = task->data.size() == kProfileSize + 6 ? uint8_t(profile[778 + i]) : defaults[i];
                base[out + 0x639 + i] = id <= limits[i] ? id : defaults[i];
            }
        }
        std::memcpy(base + out + 0x692, task->data.data() + 32, 4);
        std::memcpy(base + out + 0x69E, task->data.data() + 36, 4);
        return 0;
    }
    return kLogonFailed;
}

X86_EXTERN_FUNC(__imp__sub_0042A3D2);
X86_FUNC(sub_0042A3D2) {
    auto task = stats::Find(X86_MEM32(ctx.esp + 4));
    if (!task || task != stats::tasks + 2) return __imp__sub_0042A3D2(ctx, base);
    ctx.eax = TeamDetails(base, task, X86_MEM32(ctx.esp + 20));
    ctx.esp += 24;
}

X86_EXTERN_FUNC(__imp__sub_0042A3F8);
X86_FUNC(sub_0042A3F8) {
    if (!logon.connected) return __imp__sub_0042A3F8(ctx, base);
    ctx.eax = stats::Begin(base, X86_MEM32(ctx.esp + 28), L"members", {}, 0, 0, 3);
    ctx.esp += 32;
}

X86_EXTERN_FUNC(__imp__sub_00428DFA);
X86_FUNC(sub_00428DFA) {
    auto t = stats::Find(X86_MEM32(ctx.esp + 4));
    if (!t || t != stats::tasks + 3) return __imp__sub_00428DFA(ctx, base);
    auto count = X86_MEM32(ctx.esp + 8), out = X86_MEM32(ctx.esp + 12);
    auto n = uint32_t(t->data.size() / 28);
    ctx.eax = kLogonFailed;
    if (n <= 100 && n && stats::Buffer(count, 4) && X86_MEM32(count) >= n && stats::Buffer(out, 12 * n)) {
        X86_MEM32(count) = n;
        for (unsigned i = 0; i < n; ++i) {
            std::memcpy(base + out + 12 * i, t->data.data() + 28 * i, 8);
            X86_MEM32(out + 12 * i + 8) = 0;
        }
        ctx.eax = 0;
    }
    ctx.esp += 16;
}

X86_EXTERN_FUNC(__imp__sub_0042A425);
X86_FUNC(sub_0042A425) {
    auto t = stats::Find(X86_MEM32(ctx.esp + 4));
    if (!t || t != stats::tasks + 3) return __imp__sub_0042A425(ctx, base);
    auto out = X86_MEM32(ctx.esp + 20);
    ctx.eax = kLogonFailed;
    for (size_t i = 0; i + 28 <= t->data.size(); i += 28) {
        auto record = t->data.data() + i;
        if (std::memcmp(record, base + ctx.esp + 8, 8) || !stats::Buffer(out, 0x92)) continue;
        std::memset(base + out, 0, 0x92);
        std::memcpy(base + out, record, 8);
        std::memcpy(base + out + 12, record + 8, 15);
        std::memcpy(base + out + 0x86, record + 24, 4);
        ctx.eax = 0;
        break;
    }
    ctx.esp += 24;
}

X86_EXTERN_FUNC(__imp__sub_0042A2C6);
X86_FUNC(sub_0042A2C6) {
    if (!logon.connected) return __imp__sub_0042A2C6(ctx, base);
    auto name = X86_MEM32(ctx.esp + 8);
    std::string tag;
    if (stats::Buffer(name, 32)) {
        for (unsigned i = 0; i < 16; ++i) {
            auto c = X86_MEM16(name + i * 2);
            if (!c) break;
            tag += c < 128 ? char(c) : '?';
        }
    }
    ctx.eax = tag.size() < 16 ? stats::Begin(base, X86_MEM32(ctx.esp + 24), L"create-team", tag, 0, 0, 2) : kLogonFailed;
    ctx.esp += 28;
}

X86_EXTERN_FUNC(__imp__sub_00428DE4);
X86_FUNC(sub_00428DE4) {
    auto task = stats::Find(X86_MEM32(ctx.esp + 4));
    if (!task || task != stats::tasks + 2) return __imp__sub_00428DE4(ctx, base);
    ctx.eax = TeamDetails(base, task, X86_MEM32(ctx.esp + 8));
    ctx.esp += 12;
}

// Seed the game's recent-player list only when the local session has none.
// The title owns both strings and the array, as in 0x19782A.
X86_EXTERN_FUNC(__imp__sub_003A83B0);
X86_FUNC(sub_003A83B0) {
    if (logon.connected && !X86_MEM32(0x5CEB9C) && mail::generation == live::Current().generation) {
        static uint32_t name = mem::AllocSystem(64);
        auto saved = ctx;
        for (size_t i = mail::recent.size(); name && i >= 24; i -= 24) {
            auto src = mail::recent.data() + i - 24;
            for (unsigned j = 0; j < 16; ++j) X86_MEM16(name + j * 2) = j == 15 ? 0 : uint8_t(src[8 + j]);
            ctx.eax = 0x5CEB98;
            ctx.ebx = 0x44;
            kernel::CallGuest(ctx, 0x4CF50, {0, 1});
            auto row = X86_MEM32(0x5CEB98);
            if (!row) break;
            std::memset(base + row, 0, 0x44);
            std::memcpy(base + row, src, 8);
            ctx.eax = name;
            ctx.ebx = row + 16;
            kernel::CallGuest(ctx, 0x11360, {});
            ctx.eax = name;
            ctx.ebx = row + 32;
            kernel::CallGuest(ctx, 0x11360, {});
        }
        ctx = saved;
    }
    __imp__sub_003A83B0(ctx, base);
}

// Search procedure 2 is the signed-in squad's Event Calendar. Its native
// result set contains up to 25 records of eight columns, 0x88 bytes per row.
X86_EXTERN_FUNC(__imp__sub_0042FB57);
X86_FUNC(sub_0042FB57) {
    if (!logon.connected || X86_MEM32(ctx.esp) != 0x9BD98)
        return __imp__sub_0042FB57(ctx, base);
    ctx.eax = stats::Begin(base, X86_MEM32(ctx.esp + 40), L"calendar", {}, 0, 0, 4);
    ctx.esp += 44;
}

X86_EXTERN_FUNC(__imp__sub_0042FB66);
X86_FUNC(sub_0042FB66) {
    auto task = stats::Find(X86_MEM32(ctx.esp + 4));
    if (!task || task != stats::tasks + 4) return __imp__sub_0042FB66(ctx, base);
    auto total = X86_MEM32(ctx.esp + 8), count = X86_MEM32(ctx.esp + 12);
    auto bytes = X86_MEM32(ctx.esp + 16), out = X86_MEM32(ctx.esp + 20);
    ctx.eax = kLogonFailed;
    if (stats::Buffer(total, 4) && stats::Buffer(count, 4) && stats::Buffer(bytes, 4) &&
        X86_MEM32(bytes) == 0xD48 && stats::Buffer(out, 0xD48) && task->data.size() % 48 == 0 &&
        task->data.size() <= 25 * 48) {
        std::memset(base + out, 0, 0xD48);
        auto n = uint32_t(task->data.size() / 48);
        for (unsigned i = 0; i < n; ++i) {
            auto src = task->data.data() + i * 48;
            auto row = out + i * 0x88;
            std::memcpy(base + row + 8, src, 8);
            X86_MEM64(row + 24) = uint8_t(src[8]);
            for (unsigned j = 0; j < 38; ++j) X86_MEM16(row + 56 + j * 2) = uint8_t(src[9 + j]);
        }
        X86_MEM32(total) = n;
        X86_MEM32(count) = n;
        X86_MEM32(bytes) = n * 0x88;
        ctx.eax = 0;
    }
    ctx.esp += 24;
}

// The community calendar has no Microsoft tournament topology. Reset
// the native details pane on selection and fetch the challenge on A.
X86_EXTERN_FUNC(__imp__sub_002024B0);
X86_FUNC(sub_002024B0) {
    if (!logon.connected) return __imp__sub_002024B0(ctx, base);
    kernel::CallGuest(ctx, 0x201C60, {ctx.edi, 1});
    X86_MEM32(ctx.edi + 0x54) = X86_MEM32(ctx.edi + 0x58) = 0;
    ctx.esp += 4;
}

// XOnlineTaskContinue
X86_EXTERN_FUNC(__imp__sub_00402740);
X86_FUNC(sub_00402740) {
    if (auto task = stats::Find(X86_MEM32(ctx.esp + 4))) {
        ctx.eax = stats::Poll(*task);
        ctx.esp += 8;
        return;
    }
    if (roster::Owns(X86_MEM32(ctx.esp + 4))) {
        ctx.eax = roster::Poll(X86_MEM32(ctx.esp + 4), X86_MEM32(ctx.esp));
        ctx.esp += 8;
        return;
    }
    if (auto task = match::Find(X86_MEM32(ctx.esp + 4))) {
        auto status = match::Poll(*task);
        ctx.eax = status == 1 ? 0x1500F0 : status;
        ctx.esp += 8;
        return;
    }
    if (!logon.owns(X86_MEM32(ctx.esp + 4))) return __imp__sub_00402740(ctx, base);
    ctx.esp += 8;
    auto s = live::Current();
    ctx.eax = kLogonFailed;
    if (s.config != logon.account) return;
    if (s.phase == live::Phase::Pending) ctx.eax = 0;
    if (s.phase != live::Phase::SignedIn) {
        if (s.phase == live::Phase::Failed) LOGR("Live: %s", s.status.c_str());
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
        LOGR("Live: community account authenticated");
    }
    match::Heartbeat();
    ctx.eax = kConnected;
}

// XOnlineGetLogonState. Dedicated mode restarts the executable with a
// 0x204-byte snapshot. The next process signs in again using its settings.
X86_EXTERN_FUNC(__imp__sub_00402791);
X86_FUNC(sub_00402791) {
    if (!logon.connected) return __imp__sub_00402791(ctx, base);
    auto out = X86_MEM32(ctx.esp + 4);
    ctx.esp += 8;
    ctx.eax = kLogonFailed;
    if (!stats::Buffer(out, 0x204)) return;
    X86_MEM32(out) = 0x0204014C;
    std::memcpy(base + out + 4, base + logon.users(), 4 * 0x70);
    std::memcpy(base + out + 0x1C4, logon.services, sizeof logon.services);
    ctx.eax = 0;
}

// The SDK normally unpacks the snapshot before comparing it against
// XOnlineGetUsers. Both calls must use the same provisional ID until the
// backend authenticates the newly launched process.
X86_EXTERN_FUNC(__imp__sub_0040279C);
X86_FUNC(sub_0040279C) {
    auto state = live::Current();
    if (!state.config.enabled || X86_MEM32(ctx.esp) != 0x198B37)
        return __imp__sub_0040279C(ctx, base);
    auto src = X86_MEM32(ctx.esp + 4), users = X86_MEM32(ctx.esp + 8);
    auto services = X86_MEM32(ctx.esp + 12), count = X86_MEM32(ctx.esp + 16);
    ctx.esp += 20;
    ctx.eax = kLogonFailed;
    if (!stats::Buffer(src, 0x204) || X86_MEM32(src) != 0x0204014C ||
        !stats::Buffer(users, 0x1C0) || !stats::Buffer(count, 4) ||
        !stats::Buffer(services, 64) || !live::Valid(state.config)) return;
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
    while (n < 16 && X86_MEM32(src + 0x1C4 + n * 4)) ++n;
    if (n > X86_MEM32(count)) return;
    std::memcpy(base + services, base + src + 0x1C4, n * 4);
    X86_MEM32(count) = n;
    ctx.eax = 0;
}

// XOnlineLogonTaskGetResults
X86_EXTERN_FUNC(__imp__sub_00402770);
X86_FUNC(sub_00402770) {
    if (!logon.owns(X86_MEM32(ctx.esp + 4))) return __imp__sub_00402770(ctx, base);
    ctx.esp += 8;
    ctx.eax = logon.connected ? 0 : kLogonFailed;
}

// XOnlineGetLogonUsers
X86_EXTERN_FUNC(__imp__sub_0040277B);
X86_FUNC(sub_0040277B) {
    if (!logon.active || !logon.connected) return __imp__sub_0040277B(ctx, base);
    ctx.esp += 4;
    ctx.eax = logon.users();
}

// XOnlineTaskClose
X86_EXTERN_FUNC(__imp__sub_0040274B);
X86_FUNC(sub_0040274B) {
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
    if (!logon.owns(X86_MEM32(ctx.esp + 4))) return __imp__sub_0040274B(ctx, base);
    xnet::StopLive();
    match::hosted = 0;
    logon.connected = false;
    logon.active = false;
    auto state = live::Current();
    if (state.config == logon.account && (state.phase == live::Phase::Pending || state.phase == live::Phase::SignedIn))
        live::SignOut();
    LOGR("Live: logon task closed");
    ctx.esp += 8;
    ctx.eax = 0;
}

// The title enumerates ten service identifiers during sign-in. They are
// handled locally by the compatibility layer. Leave network endpoints unset
// so the SDK never connects to legacy services.
X86_EXTERN_FUNC(__imp__sub_00402786);
X86_FUNC(sub_00402786) {
    if (!logon.active || !logon.connected || X86_MEM32(ctx.esp) != 0x198CB5)
        return __imp__sub_00402786(ctx, base);
    auto service = X86_MEM32(ctx.esp + 4);
    auto info = X86_MEM32(ctx.esp + 8);
    ctx.esp += 12;
    ctx.eax = kLogonFailed;
    if (!info || live::Current().phase != live::Phase::SignedIn) return;
    for (unsigned i = 0; i < 10; ++i) {
        if (service != X86_MEM32(0x589738 + i * 4)) continue;
        std::memset(base + info, 0, 12);
        X86_MEM32(info) = service;
        ctx.eax = 0;
        return;
    }
}

// XOnlineNotificationSetState carries six stack words including a 64-bit
// session ID. Bit zero already reflects the in-game Appear Offline option.
X86_EXTERN_FUNC(__imp__sub_0040287E);
X86_FUNC(sub_0040287E) {
    if (!logon.active || !logon.connected || X86_MEM32(ctx.esp) != 0x198ABF)
        return __imp__sub_0040287E(ctx, base);
    auto slot = X86_MEM32(ctx.esp + 4);
    auto flags = X86_MEM32(ctx.esp + 8);
    ctx.esp += 28;
    ctx.eax = slot < 4 && base[logon.users() + slot * 0x70 + 12] &&
              live::Current().phase == live::Phase::SignedIn ? 1 : kLogonFailed;
    if (ctx.eax == 1) live::NativePresence(flags);
}

// Black Arrow requires a completed QoS array before it will display the
// directory. Report availability only. No peer latency has been measured.
namespace { uint32_t directoryQos = 0; }
X86_EXTERN_FUNC(__imp__sub_0043106D);
X86_FUNC(sub_0043106D) {
    // The third lookup runs after joining. A missing completion leaves the
    // match manager in its error state and prevents searches after leaving.
    const auto caller = X86_MEM32(ctx.esp);
    if (!logon.active || !logon.connected ||
        (caller != 0x19015C && caller != 0x190226 && caller != 0x19255B))
        return __imp__sub_0043106D(ctx, base);
    auto count = X86_MEM32(ctx.esp + 4);
    auto out = X86_MEM32(ctx.esp + 48);
    ctx.esp += 52;
    ctx.eax = 10022;
    if (!out || count > match::maxResults) return;
    if (!directoryQos) directoryQos = mem::AllocSystem(8 + 24 * match::maxResults);
    if (!directoryQos) return;
    std::memset(base + directoryQos, 0, 8 + 24 * match::maxResults);
    X86_MEM32(directoryQos) = count;
    for (unsigned i = 0; i < count; ++i) base[directoryQos + 8 + 24 * i] = 3;
    X86_MEM32(out) = directoryQos;
    ctx.eax = 0;
}

X86_EXTERN_FUNC(__imp__sub_00431089);
X86_FUNC(sub_00431089) {
    if (!directoryQos || X86_MEM32(ctx.esp + 4) != directoryQos)
        return __imp__sub_00431089(ctx, base);
    ctx.esp += 8;
    ctx.eax = 0;
}
