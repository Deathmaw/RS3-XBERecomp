// Bug reports (core/report.h). Players hit problems the author cannot reproduce (another GPU, frame rate, a session of
// hours), so the release writes the evidence itself: a freeze dumps every guest thread's stack, a status line each
// minute shows what climbs over a long session, and one button gathers it all into a zip for a GitHub issue.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#include <shellapi.h>
#include <shlobj.h>

#include "core/report.h"

#include <algorithm>
#include <chrono>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include "app/app.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/d3d8.h"

#pragma comment(lib, "psapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

namespace dsound {
void DumpRecentSound();  // xdk/dsound.cpp
}

namespace xnet {
void ReportTraffic(double seconds, double fps);
}

namespace fs = std::filesystem;

namespace report {

namespace {

constexpr int kFreezeSeconds = 8;   // no new frame this long with the window in front: logged as a freeze
constexpr int kStatusSeconds = 60;  // a status line this often

void Status(uint32_t frames, double seconds) {
    mem::Stats m = mem::Query();
    PROCESS_MEMORY_COUNTERS_EX pm{};
    pm.cb = sizeof(pm);
    GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pm), sizeof(pm));
    DWORD handles = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handles);
    uint64_t vram = 0, budget = 0;
    bool gpu_known = gpu::VideoMemory(vram, budget);
    LOGR("status: %.0f fps, guest memory %u of %u MB free, %zu guest handles, %d files open (%d host, %d held by pointer), process %llu MB, "
         "%lu handles, video memory %s",
         seconds > 0 ? frames / seconds : 0.0, m.available_pages / 256, m.total_pages / 256, kernel::HandleCount(),
         kernel::OpenFiles(), kernel::OpenHostFiles(), kernel::PinnedFiles(), (unsigned long long)(pm.PrivateUsage >> 20), handles,
         gpu_known ? (std::to_string(vram >> 20) + " of " + std::to_string(budget >> 20) + " MB").c_str() : "unknown");
}

bool InFront() {
    HWND hwnd = static_cast<HWND>(app::Window());
    return hwnd && IsWindowVisible(hwnd) && !IsIconic(hwnd) && GetForegroundWindow() == hwnd;
}

void Watch() {
    using clock = std::chrono::steady_clock;
    uint32_t last = d3d::Presents(), status_from = last;
    auto changed = clock::now(), status_at = changed;
    auto traffic_at = changed;
    uint32_t traffic_from = last;
    bool frozen = false;
    for (;;) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
        auto now = clock::now();
        uint32_t presents = d3d::Presents();
        if (app::kGame.network_link && now - traffic_at >= std::chrono::seconds(5)) {
            double seconds = std::chrono::duration<double>(now - traffic_at).count();
            xnet::ReportTraffic(seconds, (presents - traffic_from) / seconds);
            traffic_at = now;
            traffic_from = presents;
        }
        // in the background the game may be paused at its Swap on purpose (pause on focus loss): not a freeze
        if (presents != last || !InFront()) {
            if (frozen && presents != last)
                LOGR("watchdog: frames again after %.0f s", std::chrono::duration<double>(now - changed).count());
            last = presents;
            changed = now;
            frozen = false;
        } else if (presents && !frozen && now - changed >= std::chrono::seconds(kFreezeSeconds)) {
            frozen = true;
            LOGR("watchdog: no new frame for %d s with the window in front (a freeze, or a long load): what the game "
                 "was doing",
                 kFreezeSeconds);
            kernel::DumpThreads();
            kernel::DumpRecentFiles();
            dsound::DumpRecentSound();
            Status(0, 0);
            logx::Flush();
        }
        if (now - status_at >= std::chrono::seconds(kStatusSeconds)) {
            Status(presents - status_from, std::chrono::duration<double>(now - status_at).count());
            status_from = presents;
            status_at = now;
            logx::Flush();
        }
    }
}

// the Windows user's name and profile folder out of a text file's lines (logs name folders under C:\Users\<name>)
std::string Anonymize(std::string text) {
    auto replace_all = [&](const std::string& what, const std::string& with) {
        if (what.size() < 3) return;  // a very short name would take out ordinary words
        std::string lower = text, key = what;
        std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return char(std::tolower(c)); });
        std::string out;
        size_t at = 0;
        for (size_t hit; (hit = lower.find(key, at)) != std::string::npos; at = hit + key.size())
            out += text.substr(at, hit - at) + with;
        text = out + text.substr(at);
    };
    char buf[MAX_PATH];
    if (DWORD n = GetEnvironmentVariableA("USERPROFILE", buf, MAX_PATH); n && n < MAX_PATH) {
        std::string profile(buf, n);
        replace_all(profile, "%USERPROFILE%");
        std::replace(profile.begin(), profile.end(), '\\', '/');
        replace_all(profile, "%USERPROFILE%");
    }
    if (DWORD n = GetEnvironmentVariableA("USERNAME", buf, MAX_PATH); n && n < MAX_PATH) replace_all(std::string(buf, n), "<user>");
    if (DWORD n = GetEnvironmentVariableA("COMPUTERNAME", buf, MAX_PATH); n && n < MAX_PATH) replace_all(std::string(buf, n), "<pc>");
    return text;
}

bool CopyText(const fs::path& from, const fs::path& to) {
    std::ifstream in(from, std::ios::binary);
    if (!in) return false;
    std::stringstream ss;
    ss << in.rdbuf();
    std::ofstream out(to, std::ios::binary);
    out << Anonymize(ss.str());
    return bool(out);
}

fs::path Desktop() {
    PWSTR p = nullptr;
    fs::path dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &p))) dir = p;
    CoTaskMemFree(p);
    std::error_code ec;
    return !dir.empty() && fs::is_directory(dir, ec) ? dir : app::ExeDir();
}

// Windows' own tar (Windows 10 1803 and later) writes zip archives; false without it
bool Zip(const fs::path& folder, const fs::path& zip) {
    wchar_t sys[MAX_PATH];
    UINT n = GetSystemDirectoryW(sys, MAX_PATH);
    fs::path tar = fs::path(std::wstring(sys, n)) / L"tar.exe";
    std::error_code ec;
    if (!fs::exists(tar, ec)) return false;
    std::wstring cmd = L"\"" + tar.wstring() + L"\" -a -c -f \"" + zip.wstring() + L"\" -C \"" + folder.wstring() + L"\" .";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return false;
    WaitForSingleObject(pi.hProcess, 120000);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return code == 0 && fs::exists(zip, ec);
}

std::mutex g_create_lock;

}  // namespace

void Start() { std::thread(Watch).detach(); }

bool Create() {
    std::lock_guard<std::mutex> lock(g_create_lock);
    logx::Flush();
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t stamp[32];
    swprintf(stamp, 32, L"%04u-%02u-%02u_%02u.%02u.%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    std::wstring name = std::wstring(app::kGame.name) + L"-report-" + stamp;
    std::error_code ec;
    fs::path work = fs::temp_directory_path(ec) / name;
    fs::create_directories(work, ec);

    // the logs kept, oldest run last; the oldest one's time bounds which crash dump belongs to them
    fs::path logs = app::ExeDir() / "logs";
    fs::file_time_type oldest = fs::file_time_type::max();
    int copied = 0;
    for (const auto& e : fs::directory_iterator(logs, ec))
        if (e.path().extension() == ".log" && CopyText(e.path(), work / e.path().filename())) {
            // the game's runs only (compile.log is written once, when the game code was built)
            if (e.path().filename().string().rfind(app::kGame.log, 0) == 0) oldest = std::min(oldest, e.last_write_time(ec));
            copied++;
        }
    fs::path settings = app::SharedDir() / app::kGame.settings;
    CopyText(settings, work / settings.filename());

    // the newest crash dump from these runs (it holds the crashed program's memory, not only the game's: said in the
    // overlay and the crash box)
    fs::path dump;
    fs::file_time_type dump_time = oldest;
    for (const auto& e : fs::directory_iterator(app::ExeDir() / "CrashDumps", ec))
        if (e.path().extension() == ".dmp" && e.last_write_time(ec) >= dump_time) {
            dump = e.path();
            dump_time = e.last_write_time(ec);
        }
    if (!dump.empty()) fs::copy_file(dump, work / dump.filename(), fs::copy_options::overwrite_existing, ec);

    {
        std::ofstream readme(work / "README.txt");
        readme << "Bug report for the " << fs::path(app::kGame.title).string() << " recomp.\n\n"
               << "Attach this zip to an issue on the project's GitHub page and say what happened and what you were\n"
               << "doing. The logs (logs\\*.log, newest run first: no number, then .1 and .2) have the Windows user name\n"
               << "taken out.\n";
    }

    fs::path out = Desktop() / (name + L".zip");
    bool zipped = Zip(work, out);
    if (!zipped) {  // no tar.exe: the folder itself on the Desktop
        out = Desktop() / name;
        fs::rename(work, out, ec);
        if (ec) {
            fs::copy(work, out, fs::copy_options::recursive, ec);
            if (ec) {
                LOGR("report: could not make %ls: %s", out.c_str(), ec.message().c_str());
                return false;
            }
        }
    }
    fs::remove_all(work, ec);
    LOGR("report: %d logs%s%s into %ls", copied, dump.empty() ? "" : ", a crash dump", zipped ? "" : " (a folder: no tar.exe)",
         out.filename().c_str());
    std::wstring select = L"/select,\"" + out.wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", select.c_str(), nullptr, SW_SHOWNORMAL);
    if (app::kGame.issues) ShellExecuteW(nullptr, L"open", app::kGame.issues, nullptr, nullptr, SW_SHOWNORMAL);
    return true;
}

}  // namespace report
