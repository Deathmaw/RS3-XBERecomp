#pragma once

#include "xdk/hle.h"
#include "app/app.h"
#include "core/log.h"
#include "kernel/memory.h"
#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>

// Both titles allocate 100 native 86-byte records. The service returns a
// compact ID, tag and status for each player. Keep task handles local.
namespace {
constexpr uint32_t communityFailure = 0x80151000;
namespace roster {
uint32_t pool = 0;
bool closing = false;
std::future<live::MatchReply> fetch, change;
std::chrono::steady_clock::time_point refresh;
std::string rows;
bool Owns(uint32_t handle) {
    return pool && (handle == pool || handle == pool + 4 || handle == pool + 8);
}
uint32_t Poll(uint32_t handle, bool draining) {
    if (draining) return 0x1500F2;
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

void Start(X86Context& ctx, uint8_t* base) {
    if (!pool) pool = mem::AllocSystem(16);
    rows.clear();
    fetch = {};
    change = {};
    ctx.eax = communityFailure;
    if (pool) {
        X86_MEM32(X86_MEM32(ctx.esp + 8)) = pool;
        ctx.eax = 0;
    }
    ctx.esp += 12;
}

void StartMute(X86Context& ctx, uint8_t* base) {
    X86_MEM32(X86_MEM32(ctx.esp + 8)) = pool + 4;
    ctx.eax = 0;
    ctx.esp += 12;
}

void Enumerate(X86Context& ctx, uint8_t* base) {
    X86_MEM32(X86_MEM32(ctx.esp + 12)) = pool + 8;
    closing = false;
    refresh = {};
    ctx.eax = 0;
    ctx.esp += 16;
}

void Close(X86Context& ctx, uint8_t* base) {
    closing = true;
    ctx.eax = 0;
    ctx.esp += 8;
}

void List(X86Context& ctx, uint8_t* base) {
    auto out = X86_MEM32(ctx.esp + 12);
    uint32_t count = std::min<uint32_t>(X86_MEM32(ctx.esp + 8), uint32_t(rows.size() / 28));
    for (unsigned i = 0; out && i < count; ++i) {
        auto src = rows.data() + 28 * i;
        auto dst = base + out + 0x56 * i;
        std::memset(dst, 0, 0x56);
        std::memcpy(dst, src, 8);
        std::memcpy(dst + 12, src + 8, 15);
        std::memcpy(dst + 28, src + 24, 4);
    }
    ctx.eax = out ? count : 0;
    ctx.esp += 16;
}

void Request(X86Context& ctx, uint8_t* base) {
    ctx.eax = Change(L"request-id", X86_MEM64(ctx.esp + 8));
    ctx.esp += 20;
}

void Remove(X86Context& ctx, uint8_t* base) {
    ctx.eax = Change(L"remove-id", X86_MEM64(X86_MEM32(ctx.esp + 8)));
    ctx.esp += 12;
}

void Answer(X86Context& ctx, uint8_t* base) {
    ctx.eax = Change(X86_MEM32(ctx.esp + 12) == 1 ? L"accept-id" : L"remove-id", X86_MEM64(X86_MEM32(ctx.esp + 8)));
    ctx.esp += 16;
}

void MuteList(X86Context& ctx, uint8_t* base) {
    X86_MEM32(X86_MEM32(ctx.esp + 16)) = 0;
    X86_MEM32(X86_MEM32(ctx.esp + 24)) = 0;
    ctx.eax = 0;
    ctx.esp += 28;
}
} // namespace roster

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
    if (!pool || !Buffer(out, 4) || payload.size() > 8128) return communityFailure;
    Task& t = tasks[slot];
    if (t.pending.valid()) return communityFailure;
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
    return t.result = reply.status == 404 ? 0x80159003 : communityFailure;
}

uint32_t Personal(uint8_t* base, uint32_t args, bool writing, void (*watchRound)() = nullptr) {
    auto n = X86_MEM32(args), item = X86_MEM32(args + 4);
    if (!n || n > 32 || !Buffer(item, n * 24)) return communityFailure;
    std::string body;
    unsigned total = 0;
    bool adversarial = false;
    for (unsigned i = 0; i < n; ++i, item += 24) {
        if (X86_MEM32(item + 12) == 4) adversarial = true;
        auto fields = X86_MEM32(item + 20), count = X86_MEM32(item + 16);
        if (!count || count > 64 || !Buffer(fields, count * 16)) return communityFailure;
        total += count;
        if (total > 512) return communityFailure;
        body.append((char*)base + item, 8);
        body.append((char*)base + item + 12, 8);
        for (unsigned j = 0; j < count; ++j, fields += 16) {
            body.append((char*)base + fields, 2);
            if (!writing) continue;
            auto type = X86_MEM32(fields + 4);
            if (type < 1 || type > 3) return communityFailure;
            body.append(2, 0);
            // The guest union holds an int32, int64 or double. Only int32 has padding.
            body.append((char*)base + fields + 4, type == 1 ? 8 : 12);
            if (type == 1) body.append(4, 0);
        }
    }
    if (writing && adversarial && watchRound) watchRound();
    if (writing) LOGR("Live statistics: submitting %u views, %u fields", n, total);
    return Begin(base, X86_MEM32(args + 12), writing ? L"stat-write" : L"stat-read",
                 std::move(body), n, total, writing);
}

uint32_t Details(uint8_t* base, uint32_t args) {
    auto t = Find(X86_MEM32(args));
    auto n = X86_MEM32(args + 4), item = X86_MEM32(args + 8);
    if (!t || t->result != 0x1500F0 || t->count != n || !Buffer(item, n * 24) ||
        t->data.size() != t->columns * 16) return communityFailure;
    size_t offset = 0;
    for (unsigned i = 0; i < n; ++i, item += 24) {
        auto fields = X86_MEM32(item + 20), count = X86_MEM32(item + 16);
        if (count > 64 || !Buffer(fields, count * 16) || offset + count * 16 > t->data.size()) return communityFailure;
        std::memcpy(base + fields, t->data.data() + offset, count * 16);
        offset += count * 16;
    }
    return 0;
}

uint32_t Board(uint8_t* base, uint32_t args) {
    auto anchor = X86_MEM32(args), count = X86_MEM32(args + 8);
    auto n = X86_MEM32(args + 16), cols = X86_MEM32(args + 20);
    if (!count || count > 20 || n > 20 || !Buffer(cols, n * 2) || (anchor && !Buffer(anchor, 8)))
        return communityFailure;
    std::string payload(8, 0);
    if (anchor) std::memcpy(payload.data(), base + anchor, 8);
    payload.append((char*)base + args + 4, 16);
    payload.append((char*)base + cols, n * 2);
    return Begin(base, X86_MEM32(args + 28), L"board", std::move(payload), count, n);
}

uint32_t Results(uint8_t* base, uint32_t args) {
    auto t = Find(X86_MEM32(args));
    // RS3 allocates a 12-byte XUID and 16-byte gamertag per player
    // (0x2FB015). Black Arrow reserves 32 bytes for player or squad names.
    const unsigned rowBytes = app::kGame.title_id == 0x55530013 ? 28 : 44;
    auto n = X86_MEM32(args + 4), rows = X86_MEM32(args + 8), capacity = X86_MEM32(args + 12);
    auto fields = X86_MEM32(args + 16), total = X86_MEM32(args + 20), returned = X86_MEM32(args + 24);
    if (!t || t->result != 0x1500F0 || n != t->count || t->columns * n != capacity ||
        !Buffer(rows, n * rowBytes) || !Buffer(fields, capacity * 16) || !Buffer(total, 4) ||
        !Buffer(returned, 4) || t->data.size() < 4) return communityFailure;
    auto stride = 24 + t->columns * 16;
    auto size = t->data.size() - 4;
    if (size % stride || size / stride > n) return communityFailure;
    auto p = t->data.data();
    std::memcpy(base + total, p, 4);
    X86_MEM32(returned) = uint32_t(size / stride);
    for (unsigned i = 0; i < size / stride; ++i) {
        auto src = p + 4 + stride * i;
        auto dst = base + rows + rowBytes * i;
        std::memset(dst, 0, rowBytes);
        std::memcpy(dst, src, 8);
        if (rowBytes == 44 && uint8_t(src[7]) == 0xFE) {
            // Squad rows use the same 32-byte slot for a UTF-16 name.
            for (int j = 0; j < 15; ++j) dst[12 + j * 2] = src[8 + j];
        } else std::memcpy(dst + 12, src + 8, 15);
        std::memcpy(base + fields + t->columns * 16 * i, src + 24, t->columns * 16);
    }
    return 0;
}
} // namespace stats

} // namespace
