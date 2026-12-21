// the host: window, message loop, crash dumps; the game is described by app::kGame
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include <timeapi.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <csignal>
#include <cwchar>
#include <thread>

#include <imgui.h>
#include <backends/imgui_impl_win32.h>

#include "app/app.h"
#include "core/input.h"
#include "core/log.h"
#include "core/report.h"
#include "gpu/backend.h"
#include "image_symbols.h"
#include "kernel/kernel.h"
#include "xdk/d3d8.h"

namespace dsound {
void DumpRecentSound();  // xdk/dsound.cpp: the last sound events into the log (F9)
void SoundCheck();       // xdk/dsound.cpp: F7, the sound system's state and the last sounds started with their levels
}

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace dispatch {
uint32_t GuestAt(const void* p, uint64_t* offset);  // cpu/dispatch.cpp
}

namespace app {

namespace {

HWND g_hwnd = nullptr;
constexpr UINT kApplyDisplay = WM_APP + 1, kOpenWindow = WM_APP + 2;
bool g_mode_changed = false;
bool g_apply_posted = false;  // a display apply is waiting in the queue or running

// A supervised dedicated process must terminate after writing diagnostics.
bool supervised = false;
volatile LONG* dedicatedCounters = nullptr;

// crash dump in CrashDumps beside the exe
LONG WINAPI WriteCrashDump(EXCEPTION_POINTERS* e) {
    // the dump holds no guest memory: the guest registers and return addresses go to the log
    if (kernel::Thread* t = kernel::Current(); e && t && t->ctx) {
        auto* r = e->ExceptionRecord;
        LOGE("exception %08lX at %p on guest thread %X", r->ExceptionCode, r->ExceptionAddress, t->id);
        uint64_t into = 0;
        if (uint32_t fn = dispatch::GuestAt(r->ExceptionAddress, &into); fn && into < 0x100000)
            LOGE("  in recompiled sub_%08X (+0x%llX host bytes)", fn, (unsigned long long)into);
        if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) {
            uint64_t va = r->ExceptionInformation[1], g = uint64_t(reinterpret_cast<uintptr_t>(kernel::g_base));
            LOGE("  %s %llX, guest %08llX", r->ExceptionInformation[0] ? "write" : "read", (unsigned long long)va,
                 (unsigned long long)(va - g));
        }
        kernel::LogGuestStack(*t->ctx, 256);
    }
    auto dir = ExeDir() / "CrashDumps";
    CreateDirectoryW(dir.c_str(), nullptr);
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t name[64];
    swprintf(name, 64, L"%ls.%04u.%02u.%02u_%02u.%02u.%02u.dmp", kGame.name, t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute,
             t.wSecond);
    HANDLE f = CreateFileW((dir / name).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return EXCEPTION_CONTINUE_SEARCH;
    MINIDUMP_EXCEPTION_INFORMATION info{GetCurrentThreadId(), e, FALSE};
    MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                      MINIDUMP_TYPE(MiniDumpWithDataSegs | MiniDumpWithHandleData | MiniDumpWithThreadInfo |
                                    MiniDumpWithUnloadedModules | MiniDumpWithIndirectlyReferencedMemory),
                      e ? &info : nullptr, nullptr, nullptr);
    CloseHandle(f);
    logx::Flush();
    // once: the report zip for a GitHub issue, the player's choice (core/report.cpp)
    static std::atomic<bool> asked{false};
    if (!supervised && !asked.exchange(true)) {
        if (g_hwnd) ShowWindow(g_hwnd, SW_MINIMIZE);  // a borderless window on top would hide the box
        std::wstring text = std::wstring(kGame.short_title) +
                            L" crashed.\n\nMake a bug report? A zip with the logs and the crash dump goes on your Desktop "
                            L"(the logs have your Windows user name taken out; the crash dump is the program's memory), "
                            L"and the project's issue page opens to attach it to.";
        if (MessageBoxW(nullptr, text.c_str(), kGame.short_title, MB_YESNO | MB_ICONERROR | MB_TOPMOST | MB_SETFOREGROUND) ==
            IDYES)
            report::Create();
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void DumpThreads() {
    gpu::g_capture = true;
    for (auto& t : kernel::Threads())
        if (t->ctx) {
            LOGR("thread %X", t->id);  // release logs too: the stacks below it are errors
            kernel::LogGuestStack(*t->ctx, 768);  // deep enough to pass an exception dispatch's 1 KB scratch
        }
}

// window thread only
void ApplyNow() {
    const Settings& s = Get();
    HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFOEXW mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(mon, &mi);
    if (g_mode_changed) {
        ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
        g_mode_changed = false;
    }
    Mode out = Output();
    LONG_PTR visible = IsWindowVisible(g_hwnd) ? WS_VISIBLE : 0;  // a window held back for a splash or handover stays so
    DEVMODEW desktop{};
    desktop.dmSize = sizeof(desktop);
    EnumDisplaySettingsW(mi.szDevice, ENUM_REGISTRY_SETTINGS, &desktop);
    // the desktop's own size is no mode change: switching to it anyway blanks the screen for nothing
    if (s.display_mode == DisplayMode::Fullscreen && s.width && s.height &&
        (s.width != desktop.dmPelsWidth || s.height != desktop.dmPelsHeight)) {
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        dm.dmPelsWidth = s.width;
        dm.dmPelsHeight = s.height;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT;
        g_mode_changed = ChangeDisplaySettingsExW(mi.szDevice, &dm, nullptr, CDS_FULLSCREEN, nullptr) == DISP_CHANGE_SUCCESSFUL;
        GetMonitorInfoW(mon, &mi);
    }
    if (s.display_mode == DisplayMode::Windowed) {
        RECT r{0, 0, LONG(out.width), LONG(out.height)};
        AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        int w = r.right - r.left, h = r.bottom - r.top;
        const RECT& a = mi.rcWork;
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_OVERLAPPEDWINDOW | visible);
        SetWindowPos(g_hwnd, HWND_NOTOPMOST, a.left + (a.right - a.left - w) / 2, a.top + (a.bottom - a.top - h) / 2, w, h,
                     SWP_FRAMECHANGED);
    } else {
        const RECT& m = mi.rcMonitor;
        SetWindowLongPtrW(g_hwnd, GWL_STYLE, WS_POPUP | visible);
        SetWindowPos(g_hwnd, HWND_NOTOPMOST, m.left, m.top, m.right - m.left, m.bottom - m.top, SWP_FRAMECHANGED);
    }
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    // F10 arrives as a system key (it would open the window menu); Escape closes the overlay too
    if ((msg == WM_SYSKEYDOWN || msg == WM_KEYDOWN) && !(lp & (1 << 30))) {
        if (wp == VK_F9) {  // one frame's draw order into the log, for diagnosing
            d3d::TraceFrame();
            dsound::DumpRecentSound();  // and the last sound events and files opened (missing dialogue)
            kernel::DumpRecentFiles();
            kernel::DumpThreads();  // where each game thread is (a freeze)
            return 0;
        }
        if (wp == VK_F7) {  // the sound system's state, for a sound heard wrong (dsound.cpp SoundCheck)
            dsound::SoundCheck();
            return 0;
        }
        if (wp == VK_F8) {  // the last frames as images, for a flicker too quick to screenshot
            gpu::g_frame_history = true;
            return 0;
        }
        if (wp == VK_ESCAPE && input::CapturingKey()) {  // cancels a rebinding, the overlay stays
            input::CancelKeyCapture();
            return 0;
        }
        if (wp == VK_F10 || (wp == VK_ESCAPE && MenuOpen())) {
            ToggleMenu();
            return 0;
        }
    }
    if (msg == WM_SYSKEYUP && wp == VK_F10) return 0;
    // keyboard and mouse into the game (core/keyboard.cpp)
    if (input::OnWindowMessage(hwnd, msg, wp, lp)) return msg == WM_SETCURSOR ? TRUE : 0;
    {
        std::lock_guard lock(UiLock());
        if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hwnd, msg, wp, lp)) return 1;
    }
    if (intptr_t result = 0; kGame.message && kGame.message(hwnd, msg, wp, lp, &result)) return result;
    switch (msg) {
        case WM_KEYDOWN:
            if (wp == VK_F3) DumpThreads();
            return 0;
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                // a changed display mode steps aside for the desktop, minimized, and comes back on return; not while
                // handing over to the next instance, which runs in the same mode
                if (g_mode_changed && !kernel::g_relaunching) {
                    MONITORINFOEXW mi{};
                    mi.cbSize = sizeof(mi);
                    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTOPRIMARY), &mi);
                    ChangeDisplaySettingsExW(mi.szDevice, nullptr, nullptr, 0, nullptr);
                    g_mode_changed = false;
                    ShowWindow(hwnd, SW_MINIMIZE);
                }
            } else if (Get().display_mode == DisplayMode::Fullscreen && Get().width && Get().height && !g_mode_changed &&
                       IsWindowVisible(hwnd) && !g_apply_posted) {
                // once: restoring the window activates it again from inside the apply, and a second apply switched
                // the mode back and forth, after which presents were not taken for a while (the game stood still
                // until the next alt-tab)
                g_apply_posted = true;
                PostMessageW(hwnd, kApplyDisplay, 0, 0);
            }
            break;
        case kApplyDisplay:
            if (IsIconic(hwnd)) ShowWindow(hwnd, SW_RESTORE);
            ApplyNow();
            g_apply_posted = false;
            return 0;
        case kOpenWindow:
            CloseSplash();
            if (wp) ApplyNow();
            ShowWindow(hwnd, SW_SHOW);
            SetForegroundWindow(hwnd);
            return 0;
        case WM_CLOSE:
            LOGR("Window closed (close button, Alt+F4 or the system)");
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

std::filesystem::path ExeDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    return std::filesystem::path(p).parent_path();
}

bool Supervised() { return supervised; }

void DedicatedPulse(bool confirmed) {
    if (dedicatedCounters) InterlockedIncrement(dedicatedCounters + (confirmed ? 1 : 0));
}

std::filesystem::path SharedDir() {
    static const std::filesystem::path dir = [] {
        auto exe = ExeDir();
        std::error_code ec;
        if (kGame.launcher && std::filesystem::is_regular_file(exe.parent_path() / kGame.launcher, ec))
            return exe.parent_path();
        return exe;
    }();
    return dir;
}

int Instance() {
    static const int n = [] {
        const wchar_t* p = std::wcsstr(GetCommandLineW(), L"--instance");
        return p ? std::max(0, std::min(8, _wtoi(p + 10))) : 0;
    }();
    return n;
}

void* Window() { return g_hwnd; }

std::recursive_mutex& UiLock() {
    static std::recursive_mutex m;
    return m;
}

void ApplyDisplay() { PostMessageW(g_hwnd, kApplyDisplay, 0, 0); }
void OpenGameWindow(bool apply) { SendMessageW(g_hwnd, kOpenWindow, apply, 0); }

namespace {

// the game window's monitor's refresh rate, read again each second (a mode change, a move to another monitor); 0
// when unreadable
uint32_t RefreshRate() {
    static uint32_t rate = 0;
    static ULONGLONG next = 0;
    if (ULONGLONG now = GetTickCount64(); now >= next) {
        next = now + 1000;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        rate = GetMonitorInfoW(MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTOPRIMARY), &mi) &&
                       EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &mode) && mode.dmDisplayFrequency > 1
                   ? mode.dmDisplayFrequency
                   : 0;
    }
    return rate;
}

}  // namespace

void Pace() {
    using clock = std::chrono::steady_clock;
    static clock::time_point next = clock::now();
    uint32_t cap = Get().fps_cap;
    if (cap == kFpsCapRefresh) cap = RefreshRate();
    if (kGame.max_fps && (!cap || cap > kGame.max_fps)) cap = kGame.max_fps;
    auto now = clock::now();
    if (!cap) {
        next = now;
        return;
    }
    auto period = std::chrono::nanoseconds(1000000000ull / cap);
    next += period;
    if (next < now - period) next = now;
    while (clock::now() + std::chrono::milliseconds(2) < next) Sleep(1);
    while (clock::now() < next) std::this_thread::yield();
}

}  // namespace app

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    if (GetEnvironmentVariableW(L"RS3_DEDICATED_WATCH", nullptr, 0)) {
        app::supervised = true;
        // Private to this child and its supervisor. Keep the view for the
        // process lifetime. A suspended game cannot advance either counter.
        auto name = L"Local\\RS3Dedicated-" + std::to_wstring(GetCurrentProcessId());
        HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0, 8, name.c_str());
        if (mapping) {
            app::dedicatedCounters = static_cast<volatile LONG*>(MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, 8));
            CloseHandle(mapping);
        }
        if (!app::dedicatedCounters) return 1;
        SetEnvironmentVariableW(L"RS3_DEDICATED_WATCH", nullptr); // don't supervise a reboot to the menus
        SetErrorMode(GetErrorMode() | SEM_NOGPFAULTERRORBOX | SEM_FAILCRITICALERRORS);
    }
    SetUnhandledExceptionFilter(app::WriteCrashDump);
    std::signal(SIGABRT, [](int) { app::WriteCrashDump(nullptr); });
    timeBeginPeriod(1);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    // one log a session: a relaunch into another image carries on its predecessor's
    bool relaunched = std::wcsstr(GetCommandLineW(), L"--relaunched") != nullptr;
    std::string log = app::kGame.log;
    if (app::Instance() > 1) log += "-" + std::to_string(app::Instance());
    logx::Init((app::ExeDir() / "logs").string(), log, relaunched);
    // The C runtime allows 512 open FILE streams by default; every guest file the kernel opens is one. Past that every
    // fopen fails, existing files too: Rainbow Six 3's training loads 300+ sound voices and its pause menu then
    // crashed reading back a dump it had written (2026-12-05). 8192 is the C runtime's most.
    if (int limit = _setmaxstdio(8192); limit != 8192) LOGR("open file limit raise failed: %d", limit);
    app::Load();
    live::SetOffline(app::Get().live_offline);
    live::Configure(app::Get().live_account);
    if (app::kGame.init) app::kGame.init();
    if (relaunched && !logx::kVerbose) LOGR("Relaunched: %s", IMAGE_XBE);
    else app::LogSystem();
    // the C runtime's FILE limit, 512 by default: a long session that ran out would fail to load textures and to
    // write saves (a player's "maximum number of saved games" in GR2, 2026-12-06). 8192 is its highest.
    if (int n = _setmaxstdio(8192); n != 8192) LOGR("files: open file limit stays %d", _getmaxstdio());

    app::GameFiles game;
    if (!app::FindGame(game)) return 1;
    if (!app::PrepareGameCode(game)) return 1;

    bool splash = app::OpenSplash(), handover = app::StartHandover();

    WNDCLASSEXW wc{sizeof(wc)};
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = app::WndProc;
    wc.hInstance = inst;
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = app::kGame.name;
    RegisterClassExW(&wc);
    app::g_hwnd = CreateWindowExW(0, wc.lpszClassName, app::kGame.title, WS_POPUP, 0, 0, 1280, 720,
                                  nullptr, nullptr, inst, nullptr);
    // behind a splash the window stays hidden until the game's first frame; handed over, it is set up hidden
    if (handover) {
        app::ApplyNow();
    } else if (!splash) {
        app::ApplyNow();
        ShowWindow(app::g_hwnd, SW_SHOW);
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
    // Windows' fonts, made at the size the monitor's height wants (ImGui's own 13 px font scaled up looks blocky):
    // Consolas for the overlay's terminal look, then Segoe UI Bold for the FPS counter
    {
        wchar_t fonts[MAX_PATH];
        UINT n = GetWindowsDirectoryW(fonts, MAX_PATH);
        std::filesystem::path dir = std::filesystem::path(std::wstring(fonts, n)) / L"Fonts";
        float px = std::clamp(float(app::Desktop().height) / 720.0f * app::kMenuFontPx, app::kMenuFontPx, 4 * app::kMenuFontPx);
        auto add = [&](const wchar_t* file, float size) {
            std::error_code ec;
            std::filesystem::path font = dir / file;
            return std::filesystem::exists(font, ec) && io.Fonts->AddFontFromFileTTF(font.string().c_str(), size);
        };
        if (!add(L"consola.ttf", px) && !add(L"segoeui.ttf", px)) io.Fonts->AddFontDefault();
        add(L"segoeuib.ttf", px * 1.45f);
    }
    ImGui_ImplWin32_Init(app::g_hwnd);

    input::Init();
    input::AttachWindow(app::g_hwnd);
    if (app::kGame.window) app::kGame.window(app::g_hwnd);
    std::wstring hdd = app::Instance() > 1 ? L"hdd" + std::to_wstring(app::Instance()) : L"hdd";
    if (app::Instance())
        SetWindowTextW(app::g_hwnd, (std::wstring(app::kGame.title) + L" [" + std::to_wstring(app::Instance()) + L"]").c_str());
    if (!kernel::Boot(std::move(game.xbe), IMAGE_XBE, game.dir.string(), (app::ExeDir() / hdd).string())) {
        if (!app::supervised)
            MessageBoxW(app::g_hwnd, L"The game failed to start, see the log in the logs folder.",
                        app::kGame.short_title, MB_ICONERROR);
        return 1;
    }
    // Dedicated reboots restore the title's logon task after its menus are initialized.
    // Pre-authentication can complete that task before the lobby controls exist.
    if (!relaunched) live::AutoSignIn();
    report::Start();  // freeze watchdog and the status line each minute

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (app::g_mode_changed) ChangeDisplaySettingsW(nullptr, 0);
    logx::Flush();
    kernel::Shutdown(0);
}
