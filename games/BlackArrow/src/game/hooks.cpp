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
    if (!hosted || std::chrono::steady_clock::now() < nextBeat) return;
    nextBeat = std::chrono::steady_clock::now() + std::chrono::seconds(25);
    live::MatchRequest(L"heartbeat", Bytes(&hosted, 8));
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
    logon.account = s.config;
    logon.active = true;
    logon.connected = false;
    X86_MEM32(out) = logon.handle;
    live::SignIn(false);
    LOGR("Live: logon requested");
    ctx.eax = 0;
}

// XOnlineTaskContinue
X86_EXTERN_FUNC(__imp__sub_00402740);
X86_FUNC(sub_00402740) {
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
        logon.connected = true;
        LOGR("Live: community account authenticated");
    }
    match::Heartbeat();
    ctx.eax = kConnected;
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
