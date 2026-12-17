// RS3Launcher.exe: picks Rainbow Six 3 or Black Arrow and starts it.
// The release: RS3Launcher.exe, assets\ (both games' discs, any names, or each extracted in a folder of its own),
// compiler\ and settings.toml (shared, app::SharedDir), RainbowSix3\ and BlackArrow\ (each exe with its saves).
// The window is cut across the middle: Rainbow Six 3's title picture on top, Black Arrow's below, each the logo band of
// the game's own boot splash (Splash.tga at the top of the player's own disc: nothing of the games ships with the launcher). The
// half under the mouse (or picked with the arrows / D-pad) lights up; a click, Enter or A starts it. A game without
// its disc is greyed with a note. Always shown, so players see they can add Black Arrow. The bottom left corner shows
// the games' Language (settings.toml): a click on it, L or Y opens a list to choose from.
// The top right corner shows this version, or a newer release on GitHub with a way to its page (the update check).
// --dump <folder> writes the decoded pictures as .bmp (for checking the decoder); --shot the window's picture.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <xinput.h>
#include <winhttp.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

#include "kernel/disc.h"

namespace fs = std::filesystem;

namespace {

struct Game {
    const wchar_t* name;    // the exe and its folder
    const wchar_t* title;   // shown when its disc is missing
    uint32_t title_id;
    fs::path xbe_dir;       // extracted copy's folder, or
    fs::path iso;           // its disc image
    bool found = false;
    int w = 0, h = 0;       // the title picture, BGRA
    std::vector<uint32_t> art;
};

Game g_games[2] = {
    {L"RainbowSix3", L"Rainbow Six 3", 0x55530013},
    {L"BlackArrow", L"Rainbow Six 3: Black Arrow", 0x55530037},
};

fs::path g_home;           // the launcher's folder
fs::path g_assets;
int g_pick = -1;           // the half picked by keys or pad (-1: none, the mouse decides)
int g_hover = -1;          // the half under the mouse
float g_light[2] = {0.8f, 0.8f};  // each half's brightness, eased toward its target
HWND g_hwnd = nullptr;
int g_cw = 0, g_ch = 0;    // client size
std::vector<uint32_t> g_scaled[2];  // each picture at the client size
HFONT g_small = nullptr;


uint32_t U32(const uint8_t* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

// --- finding the games ---------------------------------------------------------------------------------------

// the title id in an xbe's certificate (+8), from its first bytes
uint32_t TitleId(const std::vector<uint8_t>& x) {
    if (x.size() < 0x200 || U32(x.data()) != 0x48454258) return 0;  // "XBEH"
    uint32_t base = U32(&x[0x104]), cert = U32(&x[0x118]);
    if (cert < base || cert - base + 12 > x.size()) return 0;
    return U32(&x[cert - base + 8]);
}

bool ReadHead(const fs::path& path, std::vector<uint8_t>& out, size_t n) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.resize(n);
    f.read(reinterpret_cast<char*>(out.data()), std::streamsize(n));
    out.resize(size_t(f.gcount()));
    return true;
}

fs::path FindAssets() {
    std::error_code ec;
    fs::path dir = g_home;
    for (int i = 0; i < 6; i++) {
        if (fs::is_directory(dir / "assets", ec)) return dir / "assets";
        if (!dir.has_parent_path() || dir.parent_path() == dir) break;
        dir = dir.parent_path();
    }
    return {};
}

Game* GameWithId(uint32_t id) {
    for (Game& g : g_games)
        if (g.title_id == id && !g.found) return &g;
    return nullptr;
}

// assets and its folders: extracted copies (default.xbe) first, then disc images, as the games look
void FindGames() {
    g_assets = FindAssets();
    if (g_assets.empty()) return;
    std::error_code ec;
    std::vector<fs::path> dirs{g_assets}, isos;
    for (auto& e : fs::directory_iterator(g_assets, ec))
        if (e.is_directory(ec)) dirs.push_back(e.path());
    std::sort(dirs.begin() + 1, dirs.end());
    std::vector<uint8_t> head;
    for (const fs::path& dir : dirs) {
        if (ReadHead(dir / "default.xbe", head, 0x10000))
            if (Game* g = GameWithId(TitleId(head))) {
                g->xbe_dir = dir;
                g->found = true;
            }
        for (auto& e : fs::directory_iterator(dir, ec)) {
            std::wstring ext = e.path().extension().wstring();
            for (auto& c : ext) c = wchar_t(towlower(c));
            if (ext == L".iso" && e.is_regular_file(ec)) isos.push_back(e.path());
        }
    }
    std::sort(isos.begin(), isos.end());
    for (const fs::path& iso : isos) {
        kernel::Disc disc;
        std::string error;
        const kernel::Disc::Entry* xbe;
        if (!disc.Open(iso, error) || !(xbe = disc.Find("default.xbe"))) continue;
        head.resize(std::min<uint32_t>(xbe->size, 0x10000));
        head.resize(disc.Read(*xbe, 0, head.data(), uint32_t(head.size())));
        if (Game* g = GameWithId(TitleId(head))) {
            g->iso = iso;
            g->found = true;
        }
    }
}

bool LoadFile(const Game& g, const char* path, std::vector<uint8_t>& out) {
    if (!g.iso.empty()) {
        kernel::Disc disc;
        std::string error;
        return disc.Open(g.iso, error) && disc.Load(path, out);
    }
    std::ifstream f(g.xbe_dir / path, std::ios::binary);
    if (!f) return false;
    out.assign(std::istreambuf_iterator<char>(f), {});
    return true;
}

// --- the title pictures --------------------------------------------------------------------------------------

// Splash.tga: 640x480, uncompressed (2) or run length (10) true colour, 24 or 32 bits, BGR(A), rows from the bottom
// unless the descriptor's bit 5 says top first. Rainbow Six 3's is 32 bit, Black Arrow's 24
bool LoadArt(Game& g) {
    std::vector<uint8_t> t;
    if (!LoadFile(g, "Splash.tga", t) || t.size() < 18) return false;
    uint32_t type = t[2], w = uint32_t(t[12] | t[13] << 8), h = uint32_t(t[14] | t[15] << 8), bpp = t[16] / 8u;
    bool top_first = t[17] & 0x20;
    if ((type != 2 && type != 10) || (bpp != 3 && bpp != 4) || !w || !h || w > 4096 || h > 4096 || t[1]) return false;
    std::vector<uint32_t> px(size_t(w) * h);
    size_t at = 18 + t[0], n = 0;
    auto pixel = [&](size_t i) { return 0xFF000000u | uint32_t(t[i + 2]) << 16 | uint32_t(t[i + 1]) << 8 | t[i]; };
    while (n < px.size()) {
        if (type == 2) {
            if (at + bpp > t.size()) return false;
            px[n++] = pixel(at);
            at += bpp;
            continue;
        }
        if (at >= t.size()) return false;
        uint32_t head = t[at++], count = (head & 0x7F) + 1;
        bool run = head & 0x80;
        if (at + (run ? 1 : count) * bpp > t.size()) return false;
        for (uint32_t k = 0; k < count && n < px.size(); k++) px[n++] = pixel(at + (run ? 0 : k * bpp));
        at += (run ? 1 : count) * bpp;
    }
    g.w = int(w);
    g.h = int(h);
    g.art.resize(px.size());
    for (uint32_t y = 0; y < h; y++)
        std::memcpy(&g.art[size_t(y) * w], &px[size_t(top_first ? y : h - 1 - y) * w], size_t(w) * 4);
    return true;
}

void WriteBmp(const fs::path& path, int w, int h, const std::vector<uint32_t>& px) {
    BITMAPFILEHEADER f{};
    BITMAPINFOHEADER i{sizeof(i), w, -h, 1, 32, BI_RGB};
    f.bfType = 0x4D42;
    f.bfOffBits = sizeof(f) + sizeof(i);
    f.bfSize = f.bfOffBits + DWORD(px.size() * 4);
    std::ofstream o(path, std::ios::binary);
    o.write(reinterpret_cast<const char*>(&f), sizeof(f));
    o.write(reinterpret_cast<const char*>(&i), sizeof(i));
    o.write(reinterpret_cast<const char*>(px.data()), std::streamsize(px.size() * 4));
}

// Each splash (640x480) is its logo in a framed band across the middle (rows kBandTop..kBandBottom), on its own
// background with Ubisoft's logo under the band: only the band is shown (user, 2026-12-14). The window is cut
// across the middle, Rainbow Six 3 on top, Black Arrow below, each half the band's own shape (BandAspect: the window's
// size follows it), so the band fills its half exactly, nothing around it (user: no filled-in space).
constexpr float kBandTop = 60, kBandBottom = 365;
constexpr float kSplashW = 640;
// the window's width over its height: two bands stacked
float BandAspect() { return kSplashW / (2 * (kBandBottom - kBandTop)); }

// half k's rows in the client: [top, bottom)
int HalfTop(int k) { return k == 0 ? 0 : g_ch / 2; }
int HalfBottom(int k) { return k == 0 ? g_ch / 2 : g_ch; }


// the picture at (fx, fy) in its pixels, bilinear, clamped to its edges
uint32_t Sample(const std::vector<uint32_t>& px, int w, int h, float fx, float fy) {
    fx = std::clamp(fx, 0.0f, w - 1.001f);
    fy = std::clamp(fy, 0.0f, h - 1.001f);
    int x0 = int(fx), y0 = int(fy);
    float tx = fx - x0, ty = fy - y0;
    const uint32_t* r0 = &px[size_t(y0) * w + x0];
    const uint32_t* r1 = r0 + w;
    uint32_t o = 0xFF000000u;
    for (int s = 0; s < 24; s += 8) {
        float a = ((r0[0] >> s) & 255) * (1 - tx) + ((r0[1] >> s) & 255) * tx;
        float b = ((r1[0] >> s) & 255) * (1 - tx) + ((r1[1] >> s) & 255) * tx;
        o |= uint32_t(a * (1 - ty) + b * ty + 0.5f) << s;
    }
    return o;
}

void ScaleArt() {
    for (int k = 0; k < 2; k++) {
        const Game& g = g_games[k];
        auto& out = g_scaled[k];
        out.assign(size_t(g_cw) * g_ch, 0xFF000000u);  // black outside its half, or with no picture
        if (g.art.empty()) continue;
        int top = HalfTop(k), h = HalfBottom(k) - top;
        float sx = float(g.w) / g_cw, sy = (kBandBottom - kBandTop) / h;
        for (int y = top; y < top + h; y++)
            for (int x = 0; x < g_cw; x++)
                out[size_t(y) * g_cw + x] =
                    Sample(g.art, g.w, g.h, (x + 0.5f) * sx - 0.5f, kBandTop + (y - top + 0.5f) * sy - 0.5f);
    }
}

// --- the language (user, 2026-12-06) --------------------------------------------------------------------------
// Both games' F10 General > Language, the "language" line in the shared settings.toml (an index into these, as the
// games' game_info.cpp list them). A drop menu in the bottom left corner (user): a click on its box, L or Y opens it;
// the mouse, the arrows or the D-pad / stick pick, a click, Enter or A chooses, Esc, B or a click outside closes.
constexpr const wchar_t* kLanguages[] = {L"English", L"French", L"German", L"Italian", L"Spanish"};
constexpr int kLanguageCount = 5;
int g_language = 0;

fs::path SettingsFile() { return g_home / "settings.toml"; }

// the settings file's top level "language = n" (before its first [section])
int LoadLanguage() {
    std::ifstream in(SettingsFile());
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line[0] == '[') break;
        size_t eq = line.find('=');
        if (eq == std::string::npos) continue;
        std::string key = line.substr(0, eq);
        key.erase(key.find_last_not_of(" \t") + 1);
        if (key != "language") continue;
        int v = int(std::atof(line.c_str() + eq + 1) + 0.5);
        return v >= 0 && v < kLanguageCount ? v : 0;
    }
    return 0;
}

// rewrites that line (or adds it before the first section), the rest of the file as it was
void SaveLanguage(int v) {
    std::vector<std::string> lines;
    {
        std::ifstream in(SettingsFile());
        std::string line;
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r') line.pop_back();
            lines.push_back(line);
        }
    }
    std::string mine = "language = " + std::to_string(v) + ".0";
    size_t at = lines.size(), section = lines.size();
    for (size_t i = 0; i < lines.size(); i++) {
        if (!lines[i].empty() && lines[i][0] == '[') {
            section = i;
            break;
        }
        size_t eq = lines[i].find('=');
        if (eq == std::string::npos) continue;
        std::string key = lines[i].substr(0, eq);
        key.erase(key.find_last_not_of(" \t") + 1);
        if (key == "language") {
            at = i;
            break;
        }
    }
    if (at < lines.size()) lines[at] = mine;
    else lines.insert(lines.begin() + section, mine);
    std::ofstream out(SettingsFile(), std::ios::trunc);
    for (const std::string& line : lines) out << line << '\n';
}

void SetLanguage(int v) {
    if (v == g_language) return;
    g_language = v;
    SaveLanguage(g_language);
}

// the drop menu: a box in the bottom left corner showing the language; open, its list goes up from it
bool g_menu_open = false;
int g_menu_lit = 0;  // the list's highlighted language

int ItemHeight() { return std::max(26, g_ch / 24); }

RECT LanguageBox() {
    int pad = std::max(10, g_ch / 60), h = ItemHeight();
    return RECT{pad, g_ch - pad - h, pad + std::max(190, g_cw / 4), g_ch - pad};
}

// language i's row in the open list, the first at the top
RECT MenuItem(int i) {
    RECT box = LanguageBox();
    int h = ItemHeight(), top = box.top - 4 - kLanguageCount * h;
    return RECT{box.left, top + i * h, box.right, top + (i + 1) * h};
}

bool InBox(const RECT& r, int x, int y) { return x >= r.left && x < r.right && y >= r.top && y < r.bottom; }

// the list row at a point, -1 for none
int MenuItemAt(int x, int y) {
    for (int i = 0; i < kLanguageCount; i++)
        if (InBox(MenuItem(i), x, y)) return i;
    return -1;
}

void OpenMenu(bool open) {
    g_menu_open = open;
    g_menu_lit = g_language;
    if (open) g_hover = -1;  // the game halves stay dark while the list is open
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

void ChooseLanguage(int i) {
    SetLanguage(i);
    OpenMenu(false);
}

void MoveMenu(int step) {
    g_menu_lit = std::clamp(g_menu_lit + step, 0, kLanguageCount - 1);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// the box (and the list when open): dark fill, a light frame, the highlighted row lighter
void DrawMenu(HDC dc) {
    HBRUSH fill = CreateSolidBrush(RGB(24, 26, 24)), lit = CreateSolidBrush(RGB(70, 84, 72)),
           frame = CreateSolidBrush(RGB(150, 160, 150));
    SelectObject(dc, g_small);
    SetTextColor(dc, RGB(230, 230, 230));
    int indent = ItemHeight() / 3;
    RECT box = LanguageBox();
    FillRect(dc, &box, g_menu_open ? lit : fill);
    FrameRect(dc, &box, frame);
    RECT t = box;
    t.left += indent;
    t.right -= indent;
    std::wstring text = std::wstring(L"Language: ") + kLanguages[g_language];
    DrawTextW(dc, text.c_str(), -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    DrawTextW(dc, g_menu_open ? L"▼" : L"▲", -1, &t, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    if (!g_menu_open) {
        // beside it: the controller's button for it, and that both games take it
        RECT hint{box.right + indent, box.top, g_cw, box.bottom};
        SetTextColor(dc, RGB(190, 190, 190));
        DrawTextW(dc, L"Y on a controller. Both games, next start", -1, &hint, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    } else {
        RECT all{box.left, MenuItem(0).top, box.right, MenuItem(kLanguageCount - 1).bottom};
        FillRect(dc, &all, fill);
        for (int i = 0; i < kLanguageCount; i++) {
            RECT r = MenuItem(i);
            if (i == g_menu_lit) FillRect(dc, &r, lit);
            r.left += indent;
            SetTextColor(dc, i == g_language ? RGB(255, 255, 255) : RGB(210, 210, 210));
            std::wstring name = std::wstring(i == g_language ? L"✓ " : L"    ") + kLanguages[i];
            DrawTextW(dc, name.c_str(), -1, &r, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        }
        FrameRect(dc, &all, frame);
    }
    DeleteObject(fill);
    DeleteObject(lit);
    DeleteObject(frame);
}

// --- the update check ------------------------------------------------------------------------------------------
// This release's version (release.ps1 refuses to pack a zip whose version differs). At the start a background thread
// asks GitHub for the latest release's tag (nothing about the player is sent: one GET of the public API); a newer one
// shows a box in the top right corner that opens the release page in the browser (a click, U or X on a controller).
// No internet, an error or an odd answer: nothing is shown but this version.
constexpr const wchar_t* kVersion = L"0.9";
constexpr const wchar_t* kRepo = L"PepperBelly01/RS3-XBERecomp";
constexpr UINT kUpdateFound = WM_APP + 1;  // the check's answer: g_latest is set
std::wstring g_latest;                      // the newer release's tag ("v1.3"), empty when none

// "v1.10.2" as numbers, empty if it is not a version
std::vector<int> VersionParts(const std::wstring& tag) {
    std::vector<int> parts;
    size_t i = !tag.empty() && (tag[0] == L'v' || tag[0] == L'V') ? 1 : 0;
    while (i < tag.size()) {
        if (!iswdigit(tag[i])) return {};
        int n = 0;
        while (i < tag.size() && iswdigit(tag[i]) && n < 100000) n = n * 10 + (tag[i++] - L'0');
        parts.push_back(n);
        if (i < tag.size() && tag[i++] != L'.') return {};
        if (i == tag.size() && tag.back() == L'.') return {};
    }
    return parts;
}

bool Newer(const std::wstring& tag, const std::wstring& than) {
    std::vector<int> a = VersionParts(tag), b = VersionParts(than);
    if (a.empty() || b.empty()) return false;
    a.resize(std::max(a.size(), b.size()));
    b.resize(a.size());
    return a > b;
}

// GET api.github.com/repos/<kRepo>/releases/latest, its "tag_name"; empty on any failure
std::wstring LatestTag() {
    std::string body;
    HINTERNET session = WinHttpOpen(L"RS3Launcher", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                    WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return {};
    WinHttpSetTimeouts(session, 5000, 5000, 5000, 5000);
    HINTERNET connect = WinHttpConnect(session, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0);
    std::wstring path = std::wstring(L"/repos/") + kRepo + L"/releases/latest";
    HINTERNET request = connect ? WinHttpOpenRequest(connect, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                                     WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE)
                                : nullptr;
    DWORD status = 0, size = sizeof(status);
    if (request &&
        WinHttpSendRequest(request, L"Accept: application/vnd.github+json\r\n", DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0,
                           0) &&
        WinHttpReceiveResponse(request, nullptr) &&
        WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                            &status, &size, WINHTTP_NO_HEADER_INDEX) &&
        status == 200) {
        for (DWORD n = 0; WinHttpQueryDataAvailable(request, &n) && n && body.size() < 1 << 20;) {
            std::string chunk(n, '\0');
            DWORD got = 0;
            if (!WinHttpReadData(request, chunk.data(), n, &got) || !got) break;
            body.append(chunk.data(), got);
        }
    }
    if (request) WinHttpCloseHandle(request);
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    size_t at = body.find("\"tag_name\"");
    if (at == std::string::npos) return {};
    at = body.find('"', body.find(':', at) + 1);
    size_t end = at == std::string::npos ? at : body.find('"', at + 1);
    if (end == std::string::npos || end - at > 32) return {};
    std::string tag = body.substr(at + 1, end - at - 1);
    return VersionParts(std::wstring(tag.begin(), tag.end())).empty() ? std::wstring{} : std::wstring(tag.begin(), tag.end());
}

void StartUpdateCheck() {
    std::thread([] {
        std::wstring tag = LatestTag();
        if (Newer(tag, kVersion)) {
            g_latest = tag;
            PostMessageW(g_hwnd, kUpdateFound, 0, 0);
        }
    }).detach();
}

// the release page, in the player's browser (a fixed address: nothing from the answer goes in it)
void OpenReleasePage() {
    std::wstring url = std::wstring(L"https://github.com/") + kRepo + L"/releases/latest";
    ShellExecuteW(g_hwnd, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

bool g_update_shown = false;  // set on the UI thread once kUpdateFound arrives

// the top right corner: the update box (when there is one), else the version, dim
RECT UpdateBox() {
    int pad = std::max(10, g_ch / 60), h = ItemHeight();
    return RECT{g_cw - pad - std::max(240, g_cw / 3), pad, g_cw - pad, pad + h};
}

void DrawUpdate(HDC dc) {
    SelectObject(dc, g_small);
    RECT box = UpdateBox();
    int indent = ItemHeight() / 3;
    if (!g_update_shown) {
        RECT t = box;
        t.right -= indent;
        SetTextColor(dc, RGB(150, 150, 150));
        std::wstring v = std::wstring(L"v") + kVersion;
        DrawTextW(dc, v.c_str(), -1, &t, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
        return;
    }
    HBRUSH fill = CreateSolidBrush(RGB(70, 84, 72)), frame = CreateSolidBrush(RGB(150, 160, 150));
    FillRect(dc, &box, fill);
    FrameRect(dc, &box, frame);
    RECT t = box;
    t.left += indent;
    t.right -= indent;
    SetTextColor(dc, RGB(255, 255, 255));
    std::wstring text = L"Update available: " + g_latest;
    DrawTextW(dc, text.c_str(), -1, &t, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    DrawTextW(dc, L"Get it ›", -1, &t, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    // under it: how, and what to do with the zip
    RECT hint{box.left - g_cw, box.bottom + 2, box.right, box.bottom + 2 + ItemHeight()};
    SetTextColor(dc, RGB(190, 190, 190));
    DrawTextW(dc, L"Click, U or X on a controller. Unpack it over this folder: settings and saves carry over.", -1,
              &hint, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    DeleteObject(fill);
    DeleteObject(frame);
}

// --- the window ----------------------------------------------------------------------------------------------

// which half a point is in: 0 above the cut across the middle, 1 below
int HalfAt(int, int y) { return y < g_ch / 2 ? 0 : 1; }

int Lit() { return g_pick >= 0 ? g_pick : g_hover; }

// each picture in its half at that half's brightness; a thin dark seam where they meet
void Compose(uint32_t* px) {
    int mid = g_ch / 2, seam = std::max(1, g_ch / 300);
    for (int y = 0; y < g_ch; y++) {
        int k = y < mid ? 0 : 1;
        float light = std::abs(y - mid) < seam ? 0.0f : g_light[k];
        for (int x = 0; x < g_cw; x++) {
            size_t i = size_t(y) * g_cw + x;
            uint32_t p = g_scaled[k][i], o = 0xFF000000u;
            for (int c = 0; c < 24; c += 8) o |= uint32_t(std::clamp(((p >> c) & 255) * light, 0.0f, 255.0f)) << c;
            px[i] = o;
        }
    }
}

void Paint(HDC dc) {
    if (g_cw <= 0 || g_ch <= 0) return;
    BITMAPINFO bi{};
    bi.bmiHeader = {sizeof(BITMAPINFOHEADER), g_cw, -g_ch, 1, 32, BI_RGB};
    void* bits = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (!bmp) return;
    Compose(static_cast<uint32_t*>(bits));
    // a missing game: its half dark, with where to put the disc
    HDC mem = CreateCompatibleDC(dc);
    HGDIOBJ old = SelectObject(mem, bmp);
    SetBkMode(mem, TRANSPARENT);
    for (int k = 0; k < 2; k++) {
        if (g_games[k].found) continue;
        std::wstring note = std::wstring(g_games[k].title) + L"\n\nNot found: put its disc image (.iso) in the assets folder";
        RECT r{0, HalfTop(k), g_cw, HalfBottom(k)};
        InflateRect(&r, -g_cw / 40, 0);
        SelectObject(mem, g_small);
        SetTextColor(mem, RGB(200, 200, 200));
        RECT m = r;
        DrawTextW(mem, note.c_str(), -1, &m, DT_CENTER | DT_WORDBREAK | DT_CALCRECT);
        int hgt = m.bottom - m.top;
        r.top = (r.top + r.bottom - hgt) / 2;
        r.bottom = r.top + hgt;
        DrawTextW(mem, note.c_str(), -1, &r, DT_CENTER | DT_WORDBREAK);
    }
    DrawMenu(mem);  // the language, bottom left
    DrawUpdate(mem);  // the version, or a newer release, top right
    BitBlt(dc, 0, 0, g_cw, g_ch, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteDC(mem);
    DeleteObject(bmp);
}

// the brightness each half heads for: the lit one full, the other dim; a missing game dim always
float LightFor(int k, int lit) { return !g_games[k].found ? 0.35f : lit < 0 ? 0.8f : lit == k ? 1.08f : 0.4f; }

bool Ease(float dt) {
    bool moving = false;
    int lit = Lit();
    for (int k = 0; k < 2; k++) {
        float target = LightFor(k, lit);
        float next = g_light[k] + (target - g_light[k]) * std::min(1.0f, dt * 12);
        if (std::fabs(next - target) < 0.004f) next = target;
        moving |= next != g_light[k];
        g_light[k] = next;
    }
    return moving;
}

void SaveLast(int k) {
    WritePrivateProfileStringW(L"launcher", L"last", g_games[k].name, (g_home / "RS3Launcher.ini").c_str());
}

int LoadLast() {
    wchar_t s[64] = {};
    GetPrivateProfileStringW(L"launcher", L"last", L"", s, 64, (g_home / "RS3Launcher.ini").c_str());
    for (int k = 0; k < 2; k++)
        if (_wcsicmp(s, g_games[k].name) == 0) return k;
    return 0;
}

void Launch(int k) {
    Game& g = g_games[k];
    if (!g.found) {
        std::wstring text = std::wstring(g.title) + L" was not found.\n\nPut its disc image (.iso) in the assets folder:\n" +
                            (g_assets.empty() ? (g_home / "assets").wstring() : g_assets.wstring());
        MessageBoxW(g_hwnd, text.c_str(), L"Rainbow Six 3", MB_ICONINFORMATION);
        return;
    }
    fs::path dir = g_home / g.name, exe = dir / (std::wstring(g.name) + L".exe");
    std::error_code ec;
    if (!fs::is_regular_file(exe, ec)) {
        MessageBoxW(g_hwnd, (exe.wstring() + L" is missing.").c_str(), L"Rainbow Six 3", MB_ICONERROR);
        return;
    }
    std::wstring cmd = L"\"" + exe.wstring() + L"\"";
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, dir.c_str(), &si, &pi)) {
        MessageBoxW(g_hwnd, (L"Could not start " + exe.wstring()).c_str(), L"Rainbow Six 3", MB_ICONERROR);
        return;
    }
    AllowSetForegroundWindow(pi.dwProcessId);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    SaveLast(k);
    DestroyWindow(g_hwnd);
}

void Pick(int k) {
    g_pick = k;
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

// a controller: D-pad or left stick picks, A starts, B leaves; on the press
void PollPads() {
    constexpr uint32_t kStickUp = 1u << 16, kStickDown = 1u << 17;  // up or left, down or right
    static uint32_t held = 0;
    uint32_t now = 0;
    for (DWORD i = 0; i < 4; i++) {
        XINPUT_STATE s{};
        if (XInputGetState(i, &s) != ERROR_SUCCESS) continue;
        now |= s.Gamepad.wButtons;
        int ax = s.Gamepad.sThumbLX, ay = s.Gamepad.sThumbLY;
        if (ax < -16000 || ay > 16000) now |= kStickUp;
        if (ax > 16000 || ay < -16000) now |= kStickDown;
    }
    uint32_t pressed = now & ~held;
    held = now;
    constexpr uint32_t kUp = XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_LEFT | kStickUp;
    constexpr uint32_t kDown = XINPUT_GAMEPAD_DPAD_DOWN | XINPUT_GAMEPAD_DPAD_RIGHT | kStickDown;
    if (g_menu_open) {  // the language list has the pad
        if (pressed & kUp) MoveMenu(-1);
        if (pressed & kDown) MoveMenu(1);
        if (pressed & XINPUT_GAMEPAD_A) ChooseLanguage(g_menu_lit);
        else if (pressed & (XINPUT_GAMEPAD_B | XINPUT_GAMEPAD_Y)) OpenMenu(false);
        return;
    }
    if (pressed & kUp) Pick(0);
    if (pressed & kDown) Pick(1);
    if ((pressed & XINPUT_GAMEPAD_X) && g_update_shown) OpenReleasePage();
    if (pressed & XINPUT_GAMEPAD_Y) OpenMenu(true);
    else if (pressed & XINPUT_GAMEPAD_A) Launch(g_pick >= 0 ? g_pick : LoadLast());
    else if (pressed & XINPUT_GAMEPAD_B) DestroyWindow(g_hwnd);
}

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_SIZE:
            g_cw = LOWORD(lp);
            g_ch = HIWORD(lp);
            ScaleArt();
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC dc = BeginPaint(hwnd, &ps);
            Paint(dc);
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_TIMER: {
            static ULONGLONG last = GetTickCount64();
            ULONGLONG now = GetTickCount64();
            if (Ease(float(now - last) / 1000)) InvalidateRect(hwnd, nullptr, FALSE);
            last = now;
            PollPads();
            return 0;
        }
        case WM_MOUSEMOVE: {
            int x = short(LOWORD(lp)), y = short(HIWORD(lp));
            if (g_menu_open) {
                int i = MenuItemAt(x, y);
                if (i >= 0 && i != g_menu_lit) {
                    g_menu_lit = i;
                    InvalidateRect(hwnd, nullptr, FALSE);
                }
            }
            // over the language box or the update box, or while the list is open, no game half lights up
            bool over_update = g_update_shown && InBox(UpdateBox(), x, y);
            int half = g_menu_open || over_update || InBox(LanguageBox(), x, y) ? -1 : HalfAt(x, y);
            if (half != g_hover || g_pick >= 0) {
                g_hover = half;
                g_pick = -1;
            }
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&t);
            return 0;
        }
        case WM_MOUSELEAVE:
            g_hover = -1;
            return 0;
        case WM_LBUTTONUP: {
            int x = short(LOWORD(lp)), y = short(HIWORD(lp));
            if (g_menu_open) {  // a row chooses it; the box or anywhere else closes the list
                int i = MenuItemAt(x, y);
                if (i >= 0) ChooseLanguage(i);
                else OpenMenu(false);
            } else if (g_update_shown && InBox(UpdateBox(), x, y)) {
                OpenReleasePage();
            } else if (InBox(LanguageBox(), x, y)) {
                OpenMenu(true);
            } else {
                Launch(HalfAt(x, y));
            }
            return 0;
        }
        case WM_KEYDOWN:
            if (g_menu_open) {  // the language list has the keys
                if (wp == VK_UP || wp == VK_LEFT) MoveMenu(-1);
                if (wp == VK_DOWN || wp == VK_RIGHT) MoveMenu(1);
                if (wp == VK_RETURN || wp == VK_SPACE) ChooseLanguage(g_menu_lit);
                if (wp == VK_ESCAPE || wp == 'L') OpenMenu(false);
                return 0;
            }
            if (wp == 'L') OpenMenu(true);
            if (wp == 'U' && g_update_shown) OpenReleasePage();
            if (wp == VK_UP || wp == VK_LEFT) Pick(0);
            if (wp == VK_DOWN || wp == VK_RIGHT) Pick(1);
            if (wp == VK_RETURN || wp == VK_SPACE) Launch(Lit() >= 0 ? Lit() : LoadLast());
            if (wp == VK_ESCAPE) DestroyWindow(hwnd);
            return 0;
        case kUpdateFound:
            g_update_shown = true;
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_DPICHANGED: {
            const RECT* r = reinterpret_cast<const RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER);
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

}  // namespace

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int show) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    wchar_t self[MAX_PATH];
    GetModuleFileNameW(nullptr, self, MAX_PATH);
    g_home = fs::path(self).parent_path();

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    FindGames();
    for (Game& g : g_games)
        if (g.found && !LoadArt(g)) g.art.clear();
    if (argc >= 3 && std::wstring(argv[1]) == L"--dump") {
        for (Game& g : g_games)
            if (!g.art.empty()) WriteBmp(fs::path(argv[2]) / (std::wstring(g.name) + L".bmp"), g.w, g.h, g.art);
        return 0;
    }
    // --shot <file.bmp> <lit half: -1, 0 or 1>: the window's picture 960 wide, without the text (for checking)
    if (argc >= 4 && std::wstring(argv[1]) == L"--shot") {
        g_cw = 960;
        g_ch = int(960 / BandAspect() + 0.5f);
        ScaleArt();
        int lit = _wtoi(argv[3]);
        for (int k = 0; k < 2; k++) g_light[k] = LightFor(k, lit);
        std::vector<uint32_t> px(size_t(g_cw) * g_ch);
        Compose(px.data());
        WriteBmp(argv[2], g_cw, g_ch, px);
        return 0;
    }
    g_language = LoadLanguage();

    WNDCLASSEXW wc{sizeof(wc)};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32649));  // IDC_HAND
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(1));
    wc.lpszClassName = L"RS3Launcher";
    RegisterClassExW(&wc);

    // two splash bands stacked (BandAspect, about 1.05:1), about two thirds of the screen's height
    HMONITOR mon = MonitorFromPoint({0, 0}, MONITOR_DEFAULTTOPRIMARY);
    MONITORINFO mi{sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    int sh = mi.rcWork.bottom - mi.rcWork.top, sw = mi.rcWork.right - mi.rcWork.left;
    int ch = std::max(400, sh * 2 / 3), cw = int(ch * BandAspect() + 0.5f);
    DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX;
    RECT r{0, 0, cw, ch};
    AdjustWindowRectEx(&r, style, FALSE, 0);
    int ww = r.right - r.left, wh = r.bottom - r.top;
    g_hwnd = CreateWindowExW(0, wc.lpszClassName, L"Rainbow Six 3", style, mi.rcWork.left + (sw - ww) / 2,
                             mi.rcWork.top + (sh - wh) / 2, ww, wh, nullptr, nullptr, inst, nullptr);
    if (!g_hwnd) return 1;
    int dpi = int(GetDpiForWindow(g_hwnd));
    g_small = CreateFontW(-MulDiv(15, dpi, 96), 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, CLEARTYPE_QUALITY, 0, L"Segoe UI");
    for (int k = 0; k < 2; k++) g_light[k] = g_games[k].found ? 0.8f : 0.35f;
    ShowWindow(g_hwnd, show);
    SetTimer(g_hwnd, 1, 16, nullptr);
    StartUpdateCheck();

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    DeleteObject(g_small);
    return 0;
}
