// The sampling profiler (XBE_PROFILE, diag::Profile): where the CPU time goes, for finding what to make faster.
//
// A thread of its own wakes about 500 times a second and samples each busy thread (more than 5% of a core in the last
// second, by GetThreadTimes): it suspends it, reads its registers and walks its stack (RtlVirtualUnwind, the modules'
// own unwind tables: recompiled code nests host frames as deep as the guest's calls), then lets it go. Nothing is
// allocated while a thread is suspended (it may hold the heap's lock): the walk goes into a fixed array.
//
// Each frame is named: recompiled game code by its guest function (sub_XXXXXX, the game code DLL's X86FuncMappings,
// or its [xbe] name), the runtime and other modules by their symbols (dbghelp, the exe's .pdb when it is beside the
// exe) or as module+offset. Every 60 s the log gets, per busy thread: its CPU use, the functions it was in at the
// moment of the sample ("self": where the time is spent) and the guest functions anywhere on its stack ("total": the
// calls that time is spent under, a whole subsystem such as the world's update). Lines start "profile:".
#include <windows.h>
#include <dbghelp.h>
#include <tlhelp32.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "core/diag.h"
#include "core/log.h"
#include "cpu/x86_context.h"

#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "winmm.lib")

namespace dispatch {
const X86FuncMapping* Mappings();  // cpu/dispatch.cpp
}

namespace profiler {

namespace {

constexpr int kMaxFrames = 96;
// XBE_PROFILE=N: a report every N seconds (else 60): 10 to tell one area of a level from the next
DWORD ReportMs() {
    static const DWORD ms = [] {
        const char* v = std::getenv("XBE_PROFILE");
        int s = v ? std::atoi(v) : 0;
        return DWORD(s >= 2 ? s : 60) * 1000;
    }();
    return ms;
}
constexpr double kBusyShare = 0.05;  // of one core, over the last second
constexpr int kTop = 18;

struct Thread {
    DWORD id = 0;
    HANDLE handle = nullptr;
    std::string name;
    uint64_t cpu_last = 0;  // 100 ns
    uint64_t cpu_report = 0;
    bool busy = false;
    uint64_t samples = 0;  // all
    uint64_t running = 0;  // not in a wait or a sleep: what self and total are shares of
    std::unordered_map<uint64_t, uint32_t> self;    // function start (host) -> samples
    std::unordered_map<uint32_t, uint32_t> total;   // guest function -> samples it was on the stack
};

struct Host {
    uintptr_t host;
    uint32_t guest;
};
std::vector<Host> g_hosts;  // the game code's functions, by host address
uintptr_t g_dll_lo = 0, g_dll_hi = 0;
std::unordered_map<uint32_t, std::string> g_guest_names;

uint64_t Cpu(HANDLE h) {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(h, &c, &e, &k, &u)) return 0;
    return (uint64_t(k.dwHighDateTime) << 32 | k.dwLowDateTime) + (uint64_t(u.dwHighDateTime) << 32 | u.dwLowDateTime);
}

std::string ThreadName(HANDLE h, DWORD id) {
    using Fn = HRESULT(WINAPI*)(HANDLE, PWSTR*);
    static Fn get = reinterpret_cast<Fn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetThreadDescription")));
    std::string out;
    PWSTR w = nullptr;
    if (get && SUCCEEDED(get(h, &w)) && w) {
        for (PWSTR p = w; *p; p++) out += *p < 128 ? char(*p) : '?';
        LocalFree(w);
    }
    if (out.empty()) out = "thread " + std::to_string(id);
    return out;
}

void LoadGuestTable() {
    const X86FuncMapping* m = dispatch::Mappings();
    if (!m) return;
    for (; m->host; m++) g_hosts.push_back({reinterpret_cast<uintptr_t>(m->host), m->guest});
    std::sort(g_hosts.begin(), g_hosts.end(), [](const Host& a, const Host& b) { return a.host < b.host; });
    HMODULE dll = nullptr;
    if (!g_hosts.empty() &&
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(g_hosts[0].host), &dll)) {
        auto* dos = reinterpret_cast<IMAGE_DOS_HEADER*>(dll);
        auto* nt = reinterpret_cast<IMAGE_NT_HEADERS*>(reinterpret_cast<uint8_t*>(dll) + dos->e_lfanew);
        g_dll_lo = reinterpret_cast<uintptr_t>(dll);
        g_dll_hi = g_dll_lo + nt->OptionalHeader.SizeOfImage;
        // the [xbe] names (the XDK's and the runtime's own), for the guest functions that have one
        auto* symbols = reinterpret_cast<const X86Symbol*>(GetProcAddress(dll, "X86Symbols"));
        for (; symbols && symbols->name; symbols++)
            if (symbols->va) g_guest_names.emplace(symbols->va, symbols->name);
    }
}

// the guest function whose host code holds pc, 0 when pc is not in the game code
uint32_t GuestOf(uintptr_t pc) {
    if (pc < g_dll_lo || pc >= g_dll_hi || g_hosts.empty()) return 0;
    auto it = std::upper_bound(g_hosts.begin(), g_hosts.end(), pc, [](uintptr_t p, const Host& h) { return p < h.host; });
    if (it == g_hosts.begin()) return 0;
    return std::prev(it)->guest;
}

std::string GuestName(uint32_t guest) {
    auto it = g_guest_names.find(guest);
    char t[96];
    if (it != g_guest_names.end()) std::snprintf(t, sizeof t, "sub_%06X %s", guest, it->second.c_str());
    else std::snprintf(t, sizeof t, "sub_%06X", guest);
    return t;
}

std::string HostName(uint64_t start) {
    static std::unordered_map<uint64_t, std::string> cache;
    auto it = cache.find(start);
    if (it != cache.end()) return it->second;
    std::string out;
    if (uint32_t g = GuestOf(uintptr_t(start))) {
        out = GuestName(g);
    } else {
        alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
        auto* s = reinterpret_cast<SYMBOL_INFO*>(buf);
        s->SizeOfStruct = sizeof(SYMBOL_INFO);
        s->MaxNameLen = 255;
        DWORD64 off = 0;
        HMODULE mod = nullptr;
        wchar_t path[MAX_PATH] = L"?";
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               reinterpret_cast<LPCWSTR>(start), &mod))
            GetModuleFileNameW(mod, path, MAX_PATH);
        std::wstring w = path;
        std::string module;
        for (wchar_t c : w.substr(w.find_last_of(L"\\/") + 1)) module += c < 128 ? char(c) : '?';
        if (SymFromAddr(GetCurrentProcess(), start, &off, s)) out = module + "!" + s->Name;
        else {
            char t[64];
            std::snprintf(t, sizeof t, "+0x%llX", (unsigned long long)(start - reinterpret_cast<uint64_t>(mod)));
            out = module + t;
        }
    }
    cache.emplace(start, out);
    return out;
}

// a function that waits or sleeps (the system's waits, sleeps and message waits): a sample there is not work
bool IsWait(uint64_t start) {
    static std::unordered_map<uint64_t, bool> cache;
    auto it = cache.find(start);
    if (it != cache.end()) return it->second;
    std::string n = HostName(start);
    bool system = n.rfind("ntdll.dll!", 0) == 0 || n.rfind("win32u.dll!", 0) == 0 || n.rfind("KERNELBASE.dll!", 0) == 0;
    bool wait = system && (n.find("Wait") != std::string::npos || n.find("Delay") != std::string::npos ||
                           n.find("GetMessage") != std::string::npos || n.find("RemoveIoCompletion") != std::string::npos);
    cache.emplace(start, wait);
    return wait;
}

void Report(std::vector<Thread>& threads, double seconds) {
    std::vector<Thread*> busy;
    for (Thread& t : threads)
        if (t.samples) busy.push_back(&t);
    std::sort(busy.begin(), busy.end(), [](Thread* a, Thread* b) {
        return a->cpu_last - a->cpu_report > b->cpu_last - b->cpu_report;
    });
    LOGR("profile: ===== the last %.0f s: %zu busy threads =====", seconds, busy.size());
    for (Thread* t : busy) {
        double cpu = (t->cpu_last - t->cpu_report) / 1e7 / seconds * 100.0;
        double run = t->running ? double(t->running) : 1.0;
        LOGR("profile: %s: %.0f%% of a core; %llu samples, %.0f%% running, %.0f%% waiting or sleeping", t->name.c_str(),
             cpu, (unsigned long long)t->samples, t->running * 100.0 / t->samples, 100.0 - t->running * 100.0 / t->samples);
        std::vector<std::pair<uint64_t, uint32_t>> self(t->self.begin(), t->self.end());
        std::sort(self.begin(), self.end(), [](auto& a, auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < self.size() && i < size_t(kTop); i++)
            LOGR("profile:   self %5.1f%%  %s", self[i].second * 100.0 / run, HostName(self[i].first).c_str());
        std::vector<std::pair<uint32_t, uint32_t>> total(t->total.begin(), t->total.end());
        std::sort(total.begin(), total.end(), [](auto& a, auto& b) { return a.second > b.second; });
        for (size_t i = 0; i < total.size() && i < size_t(kTop); i++)
            LOGR("profile:   total %5.1f%%  %s", total[i].second * 100.0 / run, GuestName(total[i].first).c_str());
        t->samples = t->running = 0;
        t->self.clear();
        t->total.clear();
        t->cpu_report = t->cpu_last;
    }
}

// the function start of pc, through the module's unwind table (0 when it has none: a leaf function)
uint64_t FunctionStart(uint64_t pc) {
    DWORD64 image = 0;
    PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(pc, &image, nullptr);
    return f ? image + f->BeginAddress : pc;
}

// a suspended thread's stack, from its registers: the return addresses, innermost first. A stack the walk cannot read
// ends it (structured exception handling: nothing here may need unwinding)
int Walk(const CONTEXT& start, uint64_t* frames) {
    CONTEXT walk = start;
    int n = 0;
    __try {
        for (; n < kMaxFrames && walk.Rip; n++) {
            frames[n] = walk.Rip;
            DWORD64 image = 0;
            PRUNTIME_FUNCTION f = RtlLookupFunctionEntry(walk.Rip, &image, nullptr);
            if (!f) {  // a leaf function: its return address is at the stack's top
                if (n > 0 || !walk.Rsp) return n + 1;
                walk.Rip = *reinterpret_cast<DWORD64*>(walk.Rsp);
                walk.Rsp += 8;
                continue;
            }
            void* handler = nullptr;
            DWORD64 frame = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, walk.Rip, f, &walk, &handler, &frame, nullptr);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return n;
}

DWORD WINAPI Run(void*) {
    timeBeginPeriod(1);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    LoadGuestTable();
    LOGR("profile: on, %zu game functions; reports every %u s", g_hosts.size(), unsigned(ReportMs() / 1000));
    std::vector<Thread> threads;
    DWORD self_id = GetCurrentThreadId(), pid = GetCurrentProcessId();
    ULONGLONG last_scan = 0, last_report = GetTickCount64();
    std::array<uint64_t, kMaxFrames> frames;
    alignas(16) CONTEXT ctx;
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now - last_scan >= 1000) {  // the threads, and which are busy
            double span = last_scan ? double(now - last_scan) : 1000.0;
            last_scan = now;
            HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
            std::unordered_set<DWORD> alive;
            THREADENTRY32 te{sizeof te};
            for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == self_id) continue;
                alive.insert(te.th32ThreadID);
                auto it = std::find_if(threads.begin(), threads.end(), [&](const Thread& t) { return t.id == te.th32ThreadID; });
                if (it == threads.end()) {
                    HANDLE h = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE,
                                          te.th32ThreadID);
                    if (!h) continue;
                    Thread t;
                    t.id = te.th32ThreadID, t.handle = h, t.cpu_last = t.cpu_report = Cpu(h);
                    threads.push_back(std::move(t));
                    continue;
                }
                uint64_t cpu = Cpu(it->handle);
                it->busy = (cpu - it->cpu_last) / 1e4 > span * kBusyShare;
                it->cpu_last = cpu;
                if (it->busy && it->name.empty()) it->name = ThreadName(it->handle, it->id);
            }
            CloseHandle(snap);
            for (auto it = threads.begin(); it != threads.end();) {
                if (alive.count(it->id)) { ++it; continue; }
                CloseHandle(it->handle);
                it = threads.erase(it);
            }
        }
        if (now - last_report >= ReportMs()) {
            Report(threads, (now - last_report) / 1000.0);
            last_report = now;
        }
        for (Thread& t : threads) {
            if (!t.busy) continue;
            int n = 0;
            if (SuspendThread(t.handle) == DWORD(-1)) continue;
            ctx.ContextFlags = CONTEXT_FULL;
            if (GetThreadContext(t.handle, &ctx)) {
                n = Walk(ctx, frames.data());  // no allocation while the thread is held
            }
            ResumeThread(t.handle);
            if (!n) continue;
            t.samples++;
            uint64_t leaf = FunctionStart(frames[0]);
            if (IsWait(leaf)) continue;  // its stack is the wait's caller, not work
            t.running++;
            t.self[leaf]++;
            uint32_t seen[kMaxFrames];
            int seen_n = 0;
            for (int i = 0; i < n; i++) {
                uint32_t g = GuestOf(uintptr_t(frames[i]));
                if (!g || std::find(seen, seen + seen_n, g) != seen + seen_n) continue;
                seen[seen_n++] = g;
                t.total[g]++;
            }
        }
        Sleep(2);
    }
}

}  // namespace

// after the game code is loaded (kernel/boot.cpp), when XBE_PROFILE is set
void Start() {
    if (!diag::Profile()) return;
    HANDLE h = CreateThread(nullptr, 0, Run, nullptr, 0, nullptr);
    if (!h) return;
    SetThreadPriority(h, THREAD_PRIORITY_ABOVE_NORMAL);
    CloseHandle(h);
}

}  // namespace profiler
