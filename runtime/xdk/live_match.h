#pragma once

#include "app/app.h"
#include "core/log.h"
#include "kernel/memory.h"
#include "xdk/hle.h"
#include "xdk/live_relay.h"
#include <chrono>
#include <cstring>
#include <utility>

// Both Xbox titles use procedure 3 and the same 18 session attributes.
// Only the game thread touches guest records. HTTP workers receive copies.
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
void SessionCreate(X86Context& ctx, uint8_t* base, uint32_t args) {
    ctx.eax = match::Publish(base, args, false);
}

void SessionUpdate(X86Context& ctx, uint8_t* base, uint32_t args) {
    ctx.eax = match::Publish(base, args, true);
}

void SessionDelete(X86Context& ctx, uint8_t* base, uint32_t args) {
    xnet::StopLive();
    match::hosted = 0;
    ctx.eax = match::Start(base, X86_MEM32(args + 12), match::Operation::Delete,
                           L"delete", match::Bytes(base + args, 8));
}

void SessionGetInfo(X86Context& ctx, uint8_t* base, uint32_t args) {
    auto t = match::Find(X86_MEM32(args));
    if (!t || t->reply.size() != 8 || !X86_MEM32(args + 4) || !X86_MEM32(args + 8)) return;
    std::memcpy(base + X86_MEM32(args + 4), t->reply.data(), 8);
    // Relay credentials remain outside guest memory.
    std::memset(base + X86_MEM32(args + 8), 0, 16);
    ctx.eax = 0;
}

void SearchBufferSize(X86Context& ctx, uint8_t* base, uint32_t args) {
    ctx.eax = X86_MEM32(args) * 512;
}

void MatchSearch(X86Context& ctx, uint8_t* base, uint32_t args) {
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

void MatchSearchGetResults(X86Context& ctx, uint8_t* base, uint32_t args) {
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

void MatchSearchParse(X86Context& ctx, uint8_t* base, uint32_t args) {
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

// Provide the availability flags the game requires for directory results.
// No latency measurement is available for these sessions.
uint32_t directoryQos = 0;
void DirectoryQos(X86Context& ctx, uint8_t* base) {
    auto count = X86_MEM32(ctx.esp + 4);
    auto out = X86_MEM32(ctx.esp + 48);
    ctx.esp += 52;
    ctx.eax = 10022;
    if (!out || count > maxResults) return;
    if (!directoryQos) directoryQos = mem::AllocSystem(8 + 24 * maxResults);
    if (!directoryQos) return;
    std::memset(base + directoryQos, 0, 8 + 24 * maxResults);
    X86_MEM32(directoryQos) = count;
    for (unsigned i = 0; i < count; ++i) base[directoryQos + 8 + 24 * i] = 3;
    X86_MEM32(out) = directoryQos;
    ctx.eax = 0;
}

} // namespace match
} // namespace
