// The game menus with the mouse (2026-12-06): the cursor over an item selects it, a click picks it (A), as in
// AARoaS and GR2. The menus are Magma 4.1 pages (Magma\Data\*.mgm, XML): a page's BUTTONINSTs have a POSITION in
// 640x480 menu space, a LINK to an area (a BUTTON definition) whose IMAGE and TEXT children give its size, and
// NEIGHBORS for the D-pad.
//
// At run time (measured 2026-12-06, HANDOFF "Mouse in menus"):
// - a page (vtable 0x493848): name inline at +8, children vector +0x2C/+0x30, +0x40 bit 0 shown, +0x44 its focused (the top of the page stack has the input, below)
//   button. Every page stays loaded once made
// - a button (vtable 0x49382C): name inline at +4, +0x28 its placement, neighbours +0x54 up, +0x58 down, +0x5C
//   left, +0x60 right, +0x64 state (0x02 enabled, 0x08 focused). Vtable [3] Focus, [4] Unfocus: the D-pad's step
//   (0x15C2C0) is Unfocus on the old one and Focus on the new one, which tell the page
// - a placement: +4 the position keyframe (shorts x, y at +8), +0xC the area definition (name inline at +8)
// The areas' sizes are read from the .mgm files as the game opens them (GameInfo::patch_wants / patch_file, nothing
// changed), so the disc image and extracted files both work.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <map>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/app.h"
#include "live.h"
#include "core/input.h"
#include "core/log.h"
#include "gpu/screen2d.h"
#include "kernel/kernel.h"
#include "kernel/memory.h"
#include "xdk/hle.h"

// The native squad editor binds its page and label controls once, before
// opening the virtual keyboard. Keep the owner to read its current draft.
static uint32_t squadEditor;
X86_EXTERN_FUNC(__imp__sub_001EAA50);
X86_FUNC(sub_001EAA50) {
    squadEditor = ctx.edi;
    __imp__sub_001EAA50(ctx, base);
}

namespace {

// Black Arrow (2026-12-12): its Magma buttons are 0x6C bigger after the placement (Focus 0x18C5C0 reads the state at
// +0xD0, the D-pad step 0x18C300 the neighbours at +0xC0); pages and lists the same (0x376EE0, 0x18C930, 0x375A60)
constexpr uint32_t kPageVtable = 0x554550, kButtonVtable = 0x554534, kRadioVtable = 0x554EDC,
                   kCheckVtable = 0x554EFC;
constexpr uint32_t kPageChildren = 0x2C, kPageFocus = 0x44;
constexpr uint32_t kPlacement = 0x28, kNeighbours = 0xC0, kState = 0xD0;
constexpr uint8_t kEnabled = 0x02, kFocused = 0x08;
constexpr float kPageWidth = 640, kPageHeight = 480;

bool Readable(uint32_t a, uint32_t n) { return a >= 0x10000 && mem::IsCommitted(a) && mem::IsCommitted(a + n - 1); }

struct Rect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
};

// --- the areas' sizes, by name: the union of each one's shown children, as their first keyframe has them. A name can
// be defined in several files, differently: B_Rainbow28 (the debriefing's options) is 0,0-256,16 in R6IngameMenus
// and R6IngameMPMenus but 44,124-172,140 in XboxLive, and whichever file the game read first had been kept, the
// options placed 44,124 off on some runs (user, 2026-12-10). So each file's definitions are kept, and a page takes
// those of a file that defines that page
struct Defined {
    int file;
    Rect rect;
};
std::mutex g_areas_lock;
std::unordered_map<std::string, std::vector<Defined>> g_areas;
std::unordered_map<std::string, std::vector<int>> g_page_files;  // a page's name: the files defining it
int g_files = 0;                                                  // files read so far
std::unordered_map<std::string, int> g_file_ids;                 // a file's path: its number

std::string Upper(std::string s) {
    for (char& c : s) c = char(toupper(uint8_t(c)));
    return s;
}

int Tag(const std::string& text, size_t from, size_t to, const char* tag, bool& found) {
    size_t at = text.find(tag, from);
    found = at != std::string::npos && at < to;
    return found ? std::atoi(text.c_str() + at + std::strlen(tag)) : 0;
}

void ReadAreas(const char* path, const std::string& text) {
    int file;
    {
        std::lock_guard l(g_areas_lock);
        auto [it, added] = g_file_ids.emplace(Upper(path), g_files);
        if (!added) return;  // read before: its definitions are kept
        file = g_files++;
    }
    for (size_t at = text.find("<PAGE>"); at != std::string::npos; at = text.find("<PAGE>", at + 6)) {
        size_t name = text.find_first_not_of(" \t\r\n", at + 6);
        if (name == std::string::npos || text.compare(name, 6, "<NAME>") != 0) continue;
        size_t name_end = text.find("</NAME>", name);
        if (name_end == std::string::npos) continue;
        std::lock_guard l(g_areas_lock);
        g_page_files[Upper(text.substr(name + 6, name_end - name - 6))].push_back(file);
    }
    // An item's LINK can name any kind of area definition (2026-12-08: B_Button18Centered is a CHECKBOX, and the
    // difficulty page had no item placed). A definition is the tag followed by its NAME, closed on a line of its own
    // (a LINK's <AREA>name</AREA> is neither)
    size_t found = 0;
    for (const char* kind : {"BUTTON", "CHECKBOX", "LIST", "AREA"}) {
    std::string open = std::string("<") + kind + ">", close = std::string("\n</") + kind + ">";
    for (size_t at = text.find(open); at != std::string::npos; at = text.find(open, at + open.size())) {
        size_t name = text.find_first_not_of(" \t\r\n", at + open.size());
        if (name == std::string::npos || text.compare(name, 6, "<NAME>") != 0) continue;
        size_t end = text.find(close, at), name_end = text.find("</NAME>", name);
        if (end == std::string::npos || name_end > end) continue;
        std::string area = Upper(text.substr(name + 6, name_end - name - 6));
        Rect r;
        bool any = false;
        size_t child = at;  // each child's KEYFRAMES; HIDDEN 1 since the last one leaves that child out
        for (size_t k = text.find("<KEYFRAMES>", at); k < end; k = text.find("<KEYFRAMES>", k + 11)) {
            size_t hidden = text.find("<HIDDEN>1", child);
            child = text.find("</KEYFRAMES>", k);
            if (child == std::string::npos || child > end) break;
            if (hidden < k) continue;
            bool l, rt, t, b;
            int left = Tag(text, k, child, "<LEFT>", l), right = Tag(text, k, child, "<RIGHT>", rt);
            int top = Tag(text, k, child, "<TOP>", t), bottom = Tag(text, k, child, "<BOTTOM>", b);
            if (!l || !rt || !t || !b || right <= left || bottom <= top) continue;
            r = any ? Rect{std::min(r.x0, left), std::min(r.y0, top), std::max(r.x1, right), std::max(r.y1, bottom)}
                    : Rect{left, top, right, bottom};
            any = true;
        }
        if (!any) continue;
        std::lock_guard l(g_areas_lock);
        g_areas[area].push_back({file, r});
        found++;
    }
    }
    LOGR("menus: %zu areas read", found);
}

// the area of that name for the page: from a file that defines the page, else the first read
bool AreaRect(const char* name, const char* page, Rect& r) {
    std::lock_guard l(g_areas_lock);
    auto it = g_areas.find(Upper(name));
    if (it == g_areas.end() || it->second.empty()) return false;
    // areas whose image is partly see-through, trimmed to what is drawn: the main menu's bars (B_MainSection: its 512
    // wide image 0..512 is drawn 8..389, 32 high with rows 24 apart) took the cursor well right of the bar and from
    // the row above or below (as Rainbow Six 3's; measured on a user screenshot, 2026-12-14)
    if (Upper(name) == "B_MAINSECTION") {
        r = {8, 0, 389, 24};
        return true;
    }
    r = it->second.front().rect;
    // not defined by the page's own file: the System package's, which a LINK names for the shared buttons. Taken from
    // the first file read, split screen's B_Button15 was R6Menus' 128 wide one, not System's (drawn 300 wide: the
    // loadout's Equipment and Options took the mouse only on their left part; user screenshot, 2026-12-14)
    for (const Defined& d : it->second)
        for (const auto& [path, id] : g_file_ids)
            if (id == d.file && path.size() >= 10 && path.compare(path.size() - 10, 10, "SYSTEM.MGM") == 0) r = d.rect;
    auto files = g_page_files.find(Upper(page));
    if (files == g_page_files.end()) return true;
    for (const Defined& d : it->second)
        if (std::find(files->second.begin(), files->second.end(), d.file) != files->second.end()) {
            r = d.rect;
            break;
        }
    return true;
}

// --- the active page: the top of Magma's page stack (global 0x4DF7E8: entries of 8 bytes, page then a flag, from
// +4, their count at +0x10). The game's own input goes to its top page's +0x44 (0x15C7D0, from 0x222C15). Pages
// found by "shown" instead failed back from a level: P_PressStart stays shown beneath P_Main there (2026-12-06)
constexpr uint32_t kPageStack = 0x5A7E40, kStackEntries = 0x04, kStackCount = 0x10;

const char* Name(uint8_t* base, uint32_t object, uint32_t at) {
    return Readable(object + at, 32) ? (const char*)(base + object + at) : "?";
}

// a button, a radio button (0x4941C8: B_Input, B_GameType) or a checkbox (0x4941E8: B_previews): both use the
// button's Focus and Unfocus (vtable [3], [4]), so its fields to +0x68 (2026-12-08)
bool IsButton(uint8_t* base, uint32_t b) {
    if (!Readable(b, 0xD4)) return false;
    uint32_t vt = X86_MEM32(b);
    return vt == kButtonVtable || vt == kRadioVtable || vt == kCheckVtable;
}

uint32_t ActivePage(uint8_t* base) {
    uint32_t stack = X86_MEM32(kPageStack);
    if (!Readable(stack, 0x14)) return 0;
    uint32_t count = X86_MEM32(stack + kStackCount), entries = X86_MEM32(stack + kStackEntries);
    if (!count || count > 64 || !Readable(entries + (count - 1) * 8, 4)) return 0;
    uint32_t page = X86_MEM32(entries + (count - 1) * 8);
    return Readable(page, 0x48) && X86_MEM32(page) == kPageVtable ? page : 0;
}

// Split screen's loadout (P_SplitMenu, SplitScreen.mgm): each player has pages of their own drawn in their half
// (P_SplitMain_P1 / _P2: Equipment, Options, OK; P_SplitGear_Px, P_SplitOptions_Px, ...), none on the page stack. The
// game keeps each player's page in a table: [current P1, current P2, Main P1, Main P2, Gear P1, Gear P2, Wait P1, ...]
// (a memory scan while the user moved through both players' pages, 2026-12-14). Found once per loadout by that
// pattern; the player's page now, or 0
uint32_t SplitPage(uint8_t* base, int player) {
    static uint32_t table = 0;
    static uint64_t tried = 0;
    auto page_named = [&](uint32_t p, const char* name) {
        return Readable(p, 0x48) && X86_MEM32(p) == kPageVtable && std::strcmp(Name(base, p, 8), name) == 0;
    };
    if (!(Readable(table, 0x18) && page_named(X86_MEM32(table + 8), "P_SplitMain_P1") &&
          page_named(X86_MEM32(table + 0x14), "P_SplitGear_P2"))) {
        table = 0;
        uint64_t now = GetTickCount64();
        if (now - tried < 2000) return 0;  // a scan at most every 2 seconds while not found
        tried = now;
        // the page P_SplitMain_P1 itself first (its vtable, then its name), then a word pointing at it
        uint32_t main1 = 0;
        for (uint32_t blk = 0x10000; blk < 0x8000000 && !main1; blk += 0x10000) {
            if (!Readable(blk, 0x10000)) continue;
            for (uint32_t a = blk; a + 0x48 < blk + 0x10000; a += 4)
                if (X86_MEM32(a) == kPageVtable && page_named(a, "P_SplitMain_P1")) {
                    main1 = a;
                    break;
                }
        }
        for (uint32_t blk = 0x10000; main1 && blk < 0x8000000 && !table; blk += 0x10000) {
            if (!Readable(blk, 0x10000)) continue;
            for (uint32_t a = blk; a + 0x18 < blk + 0x10000; a += 4)
                if (X86_MEM32(a + 8) == main1 && page_named(X86_MEM32(a + 0xC), "P_SplitMain_P2") &&
                    page_named(X86_MEM32(a + 0x10), "P_SplitGear_P1") && page_named(X86_MEM32(a + 0x14), "P_SplitGear_P2")) {
                    table = a;
                    break;
                }
        }
        LOGR("menus: split screen's page table %s %08X", table ? "at" : "not found", table);
        if (!table) return 0;
    }
    uint32_t p = X86_MEM32(table + uint32_t(player & 1) * 4);
    return Readable(p, 0x48) && X86_MEM32(p) == kPageVtable ? p : 0;
}

// mouse.cpp: a menu page is up (the page stack's top). Abort's OK unpauses the game a few frames before the mission
// ends, and its "Reloading menus" frame, held on screen through the load, was placed as play's (squashed, black
// bands; Rainbow Six 3, user, 2026-12-14): a page up keeps the frame 4:3
}  // namespace
bool MenuPageUp(uint8_t* base) {
    uint32_t page = ActivePage(base);
    static uint32_t was = 1;
    if (page != was) LOGR("menus: page stack top %s", page ? Name(base, page, 8) : "none");
    was = page;
    return page != 0;
}
namespace {

struct Item {
    uint32_t button;
    Rect rect;
};

// a page's buttons with their places: its children, and every button its focus reaches through the neighbours
std::vector<Item> Items(uint8_t* base, uint32_t page) {
    std::vector<uint32_t> todo;
    for (uint32_t it = X86_MEM32(page + kPageChildren), end = X86_MEM32(page + kPageChildren + 4);
         it < end && it - X86_MEM32(page + kPageChildren) < 0x400 && Readable(it, 4); it += 4)
        if (IsButton(base, X86_MEM32(it))) todo.push_back(X86_MEM32(it));
    todo.push_back(X86_MEM32(page + kPageFocus));
    std::unordered_set<uint32_t> seen;
    std::vector<Item> out;
    while (!todo.empty() && seen.size() < 256) {
        uint32_t b = todo.back();
        todo.pop_back();
        if (!IsButton(base, b) || !seen.insert(b).second) continue;
        for (uint32_t d = 0; d < 4; d++) todo.push_back(X86_MEM32(b + kNeighbours + d * 4));
        uint32_t place = X86_MEM32(b + kPlacement);
        if (!Readable(place, 0x10)) continue;
        uint32_t key = X86_MEM32(place + 4), area = X86_MEM32(place + 0xC);
        Rect r;
        if (!Readable(key, 0xC)) continue;
        if (!AreaRect(Name(base, area, 8), Name(base, page, 8), r)) {
            static std::unordered_set<std::string> told;  // DIAGNOSTIC (2026-12-08): an area not read
            if (told.insert(Name(base, area, 8)).second)
                LOGR("menus: %.31s's area %.31s not read", Name(base, b, 4), Name(base, area, 8));
            continue;
        }
        int x = int16_t(X86_MEM16(key + 8)), y = int16_t(X86_MEM16(key + 0xA));
        out.push_back({b, {x + r.x0, y + r.y0, x + r.x1, y + r.y1}});
    }
    return out;
}

// --- lists (2026-12-08, the previews list measured; the map list is the same class). A LIST instance is a page child
// button (vtable 0x49382C, the page's focus while it is used) whose placement is the list itself, vtable 0x493AC0:
// +0x04 the position keyframe (shorts x, y at +8), +0x08 / +0x14 / +0x20 the item, header and footer area
// definitions (name inline +8), +0x2C the rows shown (BUTTONCOUNT), +0x30 the selected item, +0x38..+0x3C the items
// (0x34 bytes each), +0x54 bit 0 taking input. Its input handler 0x2F9050 (vtable [6]): up / down change +0x30 and call
// the button's vtable [3]. Its draw 0x2F9630: the header at the position, then n = min(rows, items) rows of the item
// area's height, the first the selected one less n / 2, kept within 0 .. items - n
constexpr uint32_t kListVtable = 0x55482C, kListKey = 0x04, kListItemArea = 0x08, kListHeaderArea = 0x14,
                   kListShown = 0x2C, kListSelected = 0x30, kListItems = 0x38, kListFlags = 0x54, kListItemSize = 0x34;

struct Row {
    uint32_t button, list;  // the page's button and its list
    int index, screen;      // the item shown, and the row on screen
    Rect rect;
};

std::vector<Row> ListRows(uint8_t* base, uint32_t page) {
    std::vector<Row> out;
    for (uint32_t it = X86_MEM32(page + kPageChildren), end = X86_MEM32(page + kPageChildren + 4);
         it < end && it - X86_MEM32(page + kPageChildren) < 0x400 && Readable(it, 4); it += 4) {
        uint32_t b = X86_MEM32(it);
        if (!IsButton(base, b)) continue;
        uint32_t list = X86_MEM32(b + kPlacement);
        if (!Readable(list, 0x58) || X86_MEM32(list) != kListVtable) continue;
        uint32_t key = X86_MEM32(list + kListKey), item = X86_MEM32(list + kListItemArea);
        uint32_t header = X86_MEM32(list + kListHeaderArea);
        Rect ir, hr;
        if (!Readable(key, 0xC) || !Readable(item, 0x28) || !AreaRect(Name(base, item, 8), Name(base, page, 8), ir)) continue;
        int x = int16_t(X86_MEM16(key + 8)), y = int16_t(X86_MEM16(key + 0xA));
        if (Readable(header, 0x28) && AreaRect(Name(base, header, 8), Name(base, page, 8), hr)) y += hr.y1 - hr.y0;
        uint32_t first = X86_MEM32(list + kListItems), last = X86_MEM32(list + kListItems + 4);
        int count = first && last > first ? int((last - first) / kListItemSize) : 0;
        int n = std::min(int(X86_MEM32(list + kListShown)), count);
        int top = int(X86_MEM32(list + kListSelected)) - n / 2;
        if (top < 0) top = 0;
        else if (top + n >= count) top = count - n;
        int height = ir.y1 - ir.y0;
        for (int i = 0; i < n; i++)
            out.push_back({b, list, top + i, i, {x + ir.x0, y + i * height + ir.y0, x + ir.x1, y + i * height + ir.y1}});
    }
    return out;
}

// the cursor in menu space: the 640x480 frame in the middle of the window at the shape the runtime shows (BlitFrame):
// the wide shape only for frames with 3D, so a menu is 4:3 (taken as wide, the cursor was off: a little at 16:9,
// far at 32:9, where the picture is half as tall; user, 2026-12-10)
bool CursorOnPage(float& x, float& y, int& wx, int& wy) {
    int w = 0, h = 0;
    if (!input::CursorInWindow(wx, wy, w, h) || w <= 0 || h <= 0) return false;
    float aspect = app::Widescreen() && gpu::screen2d::Frame3D() ? app::WideAspect() : 4.0f / 3.0f;
    float fw = std::min(float(w), float(h) * aspect), fh = fw / aspect;
    x = (float(wx) - (float(w) - fw) / 2) / fw * kPageWidth;
    y = (float(wy) - (float(h) - fh) / 2) / fh * kPageHeight;
    return true;
}

}  // namespace

namespace {

bool EndsWith(const char* path, const char* end) {
    size_t n = std::strlen(path), e = std::strlen(end);
    return n >= e && _stricmp(path + n - e, end) == 0;
}

// The texts of the menus (System\xboxdynamic.umd: "key=value" lines, five languages in UTF-16 and some English in 8 bits (its MainOffline_X), user 2026-12-14):
// the title screen's "PRESS START" says ENTER, and the main menu's X prompt (MainOffline_X, Xbox Live's sign in) says
// Quit, as X now quits there (MainMenuQuitPad). Each value keeps its length (padded with spaces): only the words change
void ReplaceValue(std::vector<uint8_t>& d, const char* key, std::u16string (*change)(const std::u16string&), int& n) {
    for (size_t w : {2, 1}) {  // UTF-16, then 8 bits
        std::u16string k;
        for (const char* c = key; *c; c++) k += char16_t(*c);
        k += u'=';
        size_t count = d.size() / w;
        auto at = [&](size_t i) { return w == 2 ? char16_t(d[i * 2] | d[i * 2 + 1] << 8) : char16_t(d[i]); };
        for (size_t i = 0; i + k.size() < count; i++) {
            size_t j = 0;
            while (j < k.size() && at(i + j) == k[j]) j++;
            if (j < k.size() || (i && at(i - 1) != u'\n')) continue;
            size_t from = i + k.size(), to = from;
            while (to < count && at(to) != u'\r' && at(to) != u'\n') to++;
            std::u16string value;
            for (size_t p = from; p < to; p++) value += at(p);
            std::u16string now = change(value);
            if (now.empty() || now == value) continue;
            now.resize(value.size(), u' ');
            for (size_t p = 0; p < now.size(); p++) {
                d[(from + p) * w] = uint8_t(now[p]);
                if (w == 2) d[(from + p) * 2 + 1] = uint8_t(now[p] >> 8);
            }
            n++;
        }
    }
}

std::u16string StartToEnter(const std::u16string& v) {
    std::u16string s = v;
    size_t p = s.find(u"START");
    if (p == std::u16string::npos) return {};
    s.replace(p, 5, u"ENTER");
    return s;
}

std::u16string SignInToQuit(const std::u16string& v) {
    static const std::pair<const char16_t*, const char16_t*> kWords[] = {
        {u"SIGN IN", u"QUIT"},     {u"S'INSCRIRE", u"QUITTER"}, {u"CONNEXION", u"QUITTER"},
        {u"ANMELDEN", u"BEENDEN"}, {u"CONNETTI", u"ESCI"},
        {u"ENTRAR", u"SALIR"}};
    for (const auto& [was, now] : kWords)
        if (v == was) return now;
    return {};
}

}  // namespace

// GameInfo::patch_wants / patch_file (game_info.cpp): the menu files are read, never changed; the texts file is
bool MenusWants(const char* path) { return EndsWith(path, ".mgm") || EndsWith(path, "xboxdynamic.umd"); }

bool OptionsMenuFile(std::vector<uint8_t>& data);  // options_menu.cpp: the recomp settings page

bool MenusFile(const char* path, std::vector<uint8_t>& data) {
    // Options.mgm: the recomp settings page added (options_menu.cpp), before the areas are read from it
    bool pages = EndsWith(path, "Options.mgm") && OptionsMenuFile(data);
    if (EndsWith(path, ".mgm")) ReadAreas(path, std::string(data.begin(), data.end()));
    if (!EndsWith(path, "xboxdynamic.umd")) return pages;
    int n = 0;
    ReplaceValue(data, "L_PressStart", StartToEnter, n);
    if (!blackarrow::LiveEnabled()) ReplaceValue(data, "MainOffline_X", SignInToQuit, n);
    LOGR("menus: %s, %d texts changed (PRESS ENTER, X %s)", path, n, blackarrow::LiveEnabled() ? "Sign In" : "Quit");
    return n > 0;
}

// Reuse the original Recruiters list and Event Calendar. A opens a game
// dialog. Only a subsequent, separate button press can act on that row.
namespace mail {
void Show(X86Context& ctx, uint8_t* base, const std::string& text);
}
namespace {
enum class LeaguePage { None, Squad, Create, Directory, Calendar, Statistics };
std::atomic<LeaguePage> leagueFocus{LeaguePage::None};
std::atomic<int> leagueButton{-1};

struct League {
    uint64_t generation = 0;
    uint32_t list = 0;
    std::future<live::MatchReply> pending;
    std::vector<std::string> names;
    std::string target, armed;
    std::wstring operation;
    int choice = -1;
    LeaguePage page = LeaguePage::None;
    void Request(const wchar_t* action, const std::string& value = {}) {
        operation = action;
        pending = live::CommunityRequest(action, value);
    }

    void Directory(X86Context& ctx, uint8_t* base, const std::string& text) {
        if (!Readable(list, 0x58) || X86_MEM32(list) != kListVtable) return;
        static uint32_t label = mem::AllocSystem(64);
        if (!label || X86_MEM32(list + 0x38) != X86_MEM32(list + 0x3C)) return;
        auto saved = ctx;
        size_t pos = 0;
        while (pos < text.size() && names.size() < 100) {
            auto end = text.find('\n', pos);
            auto name = text.substr(pos, end - pos);
            if (name.empty() || name.size() > 24) break;
            for (unsigned i = 0; i <= name.size(); ++i) X86_MEM16(label + 2 * i) = uint8_t(name[i]);
            ctx.edi = label;
            auto row = kernel::CallGuest(ctx, 0x7D8D0, {list, 0});
            if (row != names.size()) break;
            if (X86_MEM32(list + 0x48) != X86_MEM32(list + 0x4C)) {
                ctx.esi = label;
                kernel::CallGuest(ctx, 0x376560, {list, row, 0});
            }
            names.push_back(name);
            if (!X86_MEM32(list + kListShown)) X86_MEM32(list + kListShown) = 8;
            if (end == std::string::npos) break;
            pos = end + 1;
        }
        ctx = saved;
    }

    void Update(X86Context& ctx, uint8_t* base, uint32_t active) {
        leagueFocus = LeaguePage::None;
        int key = leagueButton.exchange(-1);
        const char* name = active ? Name(base, active, 8) : "";
        if (!std::strcmp(name, "P_MsgBox")) return;
        auto focus = active ? X86_MEM32(active + kPageFocus) : 0;
        LeaguePage current = LeaguePage::None;
        if (IsButton(base, focus)) {
            if (!std::strcmp(name, "P_LiveMain") && !std::strcmp(Name(base, focus, 4), "B_Statistics"))
                current = LeaguePage::Statistics;
            if (!std::strcmp(name, "P_ClanCreation") && !std::strcmp(Name(base, focus, 4), "B_Create") &&
                Readable(squadEditor, 0xCC) && X86_MEM32(squadEditor + 0x40) == active)
                current = LeaguePage::Create;
            if (!std::strcmp(name, "P_RecruitingClans")) current = LeaguePage::Directory;
            if (!std::strcmp(name, "P_EventCalendar")) current = LeaguePage::Calendar;
            if (!std::strcmp(name, "P_Community") && !std::strcmp(Name(base, focus, 4), "B_Myclans"))
                current = LeaguePage::Squad;
        }
        if (current == LeaguePage::None) {
            if (page != current) *this = {};
            return;
        }
        auto state = live::Current();
        if (state.phase != live::Phase::SignedIn) return;
        uint32_t placement = X86_MEM32(focus + kPlacement);
        if (current != LeaguePage::Squad && current != LeaguePage::Create && current != LeaguePage::Statistics &&
            (!Readable(placement, 0x58) || X86_MEM32(placement) != kListVtable)) return;
        if (generation != state.generation || page != current || placement != list) {
            *this = {};
            generation = state.generation;
            page = current;
            list = placement;
            if (current == LeaguePage::Directory) Request(L"directory");
            key = -1;
        }
        leagueFocus = current;
        if (pending.valid()) {
            if (pending.wait_for(std::chrono::seconds(0)) != std::future_status::ready) return;
            auto result = pending.get();
            if (result.status == 200 && operation == L"directory") {
                Directory(ctx, base, result.data);
                if (!names.empty()) return;
                result.data = "No squads recruiting.";
            }
            if (result.status == 200 && operation == L"challenge")
                result.data = "Challenge #" + result.data + " sent. Open Competition to view it.";
            if (result.status == 200 && (operation == L"enlist" || operation == L"create-profile" || operation == L"edit-profile"))
                result.data += " Sign out and back in to refresh membership.";
            if (result.status == 200 && operation == L"event") {
                armed = target;
                if (result.data == "incoming") result.data = "Incoming challenge. Close this dialog. X accepts, Y declines.";
                else if (result.data == "pending") result.data = "Waiting for opponent. Close this dialog and press Y to withdraw.";
                else if (result.data == "active" || result.data == "disputed") {
                    result.data += " match. After playing, close this dialog. X claims a win, Y concedes.";
                    operation = L"vote";
                } else armed.clear();
            }
            mail::Show(ctx, base, result.data.empty() ? "Service unavailable." : result.data);
            return;
        }
        if (current == LeaguePage::Create) {
            if (key != 0) return;
            // Same UTF-16 name used by the title's team creation call.
            auto draft = X86_MEM32(squadEditor + 0x18);
            if (!draft) draft = X86_MEM32(squadEditor + 0x1C);
            auto team = Readable(draft, 12) ? X86_MEM32(draft + 8) : 0;
            auto address = Readable(team, 28) ? X86_MEM32(team + 0x18) : 0;
            if (!address && Readable(team, 28) && X86_MEM32(team + 0x14))
                address = X86_MEM32(team + 0x14) + 12;
            if (!address || !Readable(address, 0x635)) {
                mail::Show(ctx, base, "Unable to read squad details.");
                return;
            }
            // The 19-byte title extension
            // starts with a language index and an unaligned UTF-16 tag.
            std::string value;
            auto field = [&](unsigned offset, unsigned capacity) {
                for (unsigned i = 0; i < capacity; ++i) {
                    uint16_t c;
                    std::memcpy(&c, base + address + offset + i * 2, sizeof c);
                    if (!c) {
                        value += '\n';
                        return true;
                    }
                    if (c < 32 || c > 126) return false;
                    value += char(c);
                }
                return false;
            };
            bool tag = X86_MEM16(address + 0x620) == 19;
            unsigned language = tag ? base[address + 0x622] : 0;
            if (!field(0, 16) || (tag && !field(0x623, 5)) || language > 4) {
                mail::Show(ctx, base, "Check squad name, tag and language.");
                return;
            }
            if (!tag) value += '\n';
            if (!field(0x220, 256) || !field(0x20, 256) || !field(0x420, 256)) {
                mail::Show(ctx, base, "Use plain English characters for squad details.");
                return;
            }
            value += char('0' + language);
            if (tag) {
                value += '\n';
                constexpr char hex[] = "0123456789abcdef";
                for (unsigned i = 0; i < 6; ++i) {
                    auto id = base[address + 0x62D + i];
                    value += hex[id >> 4];
                    value += hex[id & 15];
                }
            }
            Request(X86_MEM32(squadEditor + 0x14) ? L"edit-profile" : L"create-profile", value);
            return;
        }
        if (current == LeaguePage::Statistics) {
            if (key == 2) Request(L"record");
            return;
        }
        if (current == LeaguePage::Squad) {
            if (key == 2) {
                if (armed != "recruit") {
                    armed = "recruit";
                    mail::Show(ctx, base, "Public recruiting lets anyone join. Close this dialog. X opens recruiting, Y closes it.");
                    return;
                }
                Request(L"recruit");
                armed.clear();
            } else if (key == 3 && armed == "recruit") {
                Request(L"close-recruiting");
                armed.clear();
            }
            return;
        }
        auto index = X86_MEM32(list + kListSelected);
        auto first = X86_MEM32(list + kListItems), end = X86_MEM32(list + kListItems + 4);
        if (end <= first || index >= (end - first) / kListItemSize) return;
        if (current == LeaguePage::Directory) {
            if (index >= names.size()) return;
            target = names[index];
        } else {
            auto row = first + index * kListItemSize;
            if (!Readable(row, kListItemSize)) return;
            auto event = X86_MEM32(row + 0x20);
            if (!Readable(event, 16) || !X86_MEM32(event + 8)) return;
            target = std::to_string(X86_MEM32(event + 8));
        }
        if (choice != int(index) || target != armed) armed.clear();
        choice = int(index);
        if (key < 0) return;
        if (key == 0 || armed.empty()) {
            if (current == LeaguePage::Calendar) Request(L"event", target);
            else {
                armed = target;
                mail::Show(ctx, base, target + "\nClose this dialog. X joins the squad. Y sends a captain's challenge.");
            }
            return;
        }
        armed.clear();
        if (current == LeaguePage::Directory) Request(key == 2 ? L"enlist" : L"challenge", target);
        else if (operation == L"vote") Request(key == 2 ? L"claim-win" : L"concede", target);
        else Request(key == 2 ? L"confirm" : L"withdraw", target);
    }
};
League league;

void LeaguePad(int port, input::Pad& p) {
    static bool held[4][4]{}, captured[4][4]{};
    auto page = leagueFocus.load();
    for (int i : {0, 2, 3}) {
        bool& previous = held[port & 3][i];
        bool down = p.analog[i] > 30;
        // A dialog can open before the initiating button is released.
        bool& swallow = captured[port & 3][i];
        if (!down) swallow = false;
        if (down && !previous && page != LeaguePage::None &&
            !(page == LeaguePage::Create && i != 0) &&
            !(page == LeaguePage::Squad && i == 0) &&
            !(page == LeaguePage::Statistics && i != 2) && !app::MenuOpen()) {
            leagueButton = i;
            swallow = true;
        }
        if (swallow) p.analog[i] = 0;
        previous = down;
    }
}
}

// The main menu's X (when community sign-in is disabled) quits the game as the overlay's Quit Game does
// (user, 2026-12-14). movement.cpp's pad hook, every port
namespace {
std::atomic<bool> g_main_page{false};
}

void MainMenuQuitPad(int port, input::Pad& p) {
    LeaguePad(port, p);
    static bool held[4] = {};
    bool& was = held[port & 3];
    if (blackarrow::LiveEnabled() || !g_main_page || app::MenuOpen()) {
        was = p.analog[2] > 30;
        return;
    }
    bool x = p.analog[2] > 30;
    p.analog[2] = 0;  // never the game's sign in
    if (x && !was) {
        LOGR("menus: X on the main menu: quit");
        PostMessageW(static_cast<HWND>(app::Window()), WM_CLOSE, 0, 0);
    }
    was = x;
}

void SetNameWheel(bool up);  // name_entry.cpp

// the left click that opened the page now shown, still held (MenusUpdate)
bool g_click_from_last_page = false;

// mouse.cpp: each update of the player's viewport; menu is whether a game menu has the input
void MenusUpdate(X86Context& ctx, uint8_t* base, bool menu, uint32_t) {
    static int last_x = -1, last_y = -1;
    static uint32_t last_page = 0, last_over = 0, last_row_list = 0;
    static int last_row = -1;
    if (!menu) {
        input::SetMenuClick(true);
        leagueFocus = LeaguePage::None;
        g_main_page = false;
        SetNameWheel(false);
        last_page = last_over = 0;
        return;
    }
    uint32_t page = ActivePage(base);
    league.Update(ctx, base, page);
    // split screen's loadout: the keyboard player's own page (P1 or P2 by the keyboard's port), drawn in their half
    if (page && std::strcmp(Name(base, page, 8), "P_SplitMenu") == 0)
        if (uint32_t own = SplitPage(base, std::max(input::KeyboardPort(), 0))) page = own;
    // the pages with the main menu's prompt bar (its X QUIT) that can be reached: Multiplayer too (user, 2026-12-14)
    g_main_page = page && (std::strcmp(Name(base, page, 8), "P_Main") == 0 ||
                           std::strcmp(Name(base, page, 8), "P_Multiplayer") == 0);
    SetNameWheel(page && std::strcmp(Name(base, page, 8), "P_VirtualKeyBoard") == 0);  // name_entry.cpp
    if (!page) {
        input::SetMenuClick(true);
        return;
    }
    std::vector<Item> items = Items(base, page);
    std::vector<Row> rows = ListRows(base, page);
    if (std::strcmp(Name(base, page, 8), "P_Community") == 0 && live::Current().phase == live::Phase::SignedIn) {
        for (const auto& it : items)
            if (std::strcmp(Name(base, it.button, 4), "B_RecruitingClans") == 0)
                X86_MEM8(it.button + kState) |= kEnabled;
    }
    // Grey Xbox Live when disabled. With no cable the game also greys System Link (0x1F288E: clears bit
    // 0x02 of the state, tells its owner [[button + 0x28]] + 0x20); Xbox Live is greyed the same way here. A greyed one
    // with the focus hands it to Split Screen through the game's own focus call (0x376E60: edi the page, esi the button)
    if (std::strcmp(Name(base, page, 8), "P_Multiplayer") == 0) {
        uint32_t split = 0;
        for (const Item& it : items)
            if (std::strcmp(Name(base, it.button, 4), "B_Split") == 0) split = it.button;
        for (const Item& it : items) {
            uint32_t b = it.button;
            const char* name = Name(base, b, 4);
            if (!(X86_MEM8(b + kState) & kEnabled)) continue;
            if ((blackarrow::LiveEnabled() || std::strcmp(name, "B_Live") != 0) &&
                (app::kGame.network_link || std::strcmp(name, "B_SystemLink") != 0)) continue;
            X86Context saved = ctx;
            if (X86_MEM32(page + kPageFocus) == b && split) {
                ctx.edi = page;
                ctx.esi = split;
                kernel::CallGuest(ctx, 0x376E60, {});
                ctx = saved;
            }
            X86_MEM8(b + kState) &= uint8_t(~kEnabled);
            ctx.ecx = X86_MEM32(b + 0x28);
            kernel::CallGuest(ctx, X86_MEM32(X86_MEM32(ctx.ecx) + 0x20), {b});
            ctx = saved;
            LOGR("menus: %s greyed", name);
        }
    }
    if (page != last_page) {
        LOGR("menus: page %s, %zu items placed, %zu list rows", Name(base, page, 8), items.size(), rows.size());
        // DIAGNOSTIC (2026-12-10, the debriefing's options off under the mouse): each place, in page pixels
        for (const Item& it : items)
            LOGR("menus:   item %.31s at %d,%d-%d,%d", Name(base, it.button, 4), it.rect.x0, it.rect.y0, it.rect.x1,
                 it.rect.y1);
        for (const Row& r : rows)
            LOGR("menus:   row %d of %.31s at %d,%d-%d,%d", r.screen, Name(base, r.button, 4), r.rect.x0, r.rect.y0,
                 r.rect.x1, r.rect.y1);
        last_page = page;
        last_over = last_row_list = 0;
        last_row = -1;
        g_click_from_last_page = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
    }
    float px, py;
    int wx, wy;
    bool on = CursorOnPage(px, py, wx, wy);
    bool moved = on && (wx != last_x || wy != last_y);
    last_x = wx;
    last_y = wy;
    // the F10 overlay open: the cursor is the overlay's, not the menu's (user, 2026-12-14: moving it in the overlay
    // highlighted the options behind it). Its place is still noted, so closing the overlay moves nothing
    if (app::MenuOpen()) {
        input::SetMenuClick(false);
        return;
    }
    // the item under the cursor: of overlapping ones, the smallest
    uint32_t over = 0;
    int over_size = 0;
    for (const Item& it : items) {
        const Rect& r = it.rect;
        if (!on || px < r.x0 || px >= r.x1 || py < r.y0 || py >= r.y1) continue;
        if (!(X86_MEM8(it.button + kState) & kEnabled)) continue;
        int size = (r.x1 - r.x0) * (r.y1 - r.y0);
        if (!over || size < over_size) {
            over = it.button;
            over_size = size;
        }
    }
    // a list row under the cursor, when no item is
    const Row* row = nullptr;
    for (const Row& r : rows)
        if (!over && on && px >= r.rect.x0 && px < r.rect.x1 && py >= r.rect.y0 && py < r.rect.y1) row = &r;
    // a click presses A on an item or a row, or anywhere on a page with no items known (a message)
    // FIX (2026-12-17, Rainbow Six 3's, menus.cpp there; user: the Input Options' sensitivity popup flickered shut
    // when clicked in its middle): the click that opened a page is still held as that page comes up, and it pressed A
    // on the new page's item under the cursor (P_OptionPopup's list, in the middle). It counts once released
    if (g_click_from_last_page && !(GetAsyncKeyState(VK_LBUTTON) & 0x8000)) g_click_from_last_page = false;
    input::SetMenuClick(!g_click_from_last_page && (over != 0 || row || (items.empty() && rows.empty())));
    if (over != last_over && over) LOGR("menus: over %s (%zu items)", Name(base, over, 4), items.size());
    last_over = over;
    // A row is chosen as the cursor comes onto it from elsewhere, not as it moves within it: choosing one scrolls the
    // list (the chosen item kept in the middle), and the item that comes under the cursor waits for the next row
    if (!row) {
        last_row = -1;
        last_row_list = 0;
    } else if (moved && (row->screen != last_row || row->list != last_row_list)) {
        last_row = row->screen;
        last_row_list = row->list;
        if (!(X86_MEM8(row->list + kListFlags) & 1)) return;  // the list does not take input now
        if (X86_MEM32(page + kPageFocus) != row->button) over = row->button;  // the list focused first, below
        if (int(X86_MEM32(row->list + kListSelected)) != row->index) {
            LOGR("menus: row %d of %.31s, item %d", row->screen, Name(base, row->button, 4), row->index);
            X86_MEM32(row->list + kListSelected) = uint32_t(row->index);
            X86Context saved = ctx;
            ctx.ecx = row->button;
            kernel::CallGuest(ctx, X86_MEM32(X86_MEM32(row->button) + 0x0C), {});  // as the list's up / down do
            ctx = saved;
        }
        if (!over) return;
    }

    // the cursor moved onto an item that is not the focused one: focus moves there as the D-pad moves it
    uint32_t focus = X86_MEM32(page + kPageFocus);
    if (!moved || !over || over == focus) return;
    X86Context saved = ctx;
    if (IsButton(base, focus)) {
        ctx.ecx = focus;
        kernel::CallGuest(ctx, X86_MEM32(X86_MEM32(focus) + 0x10), {});  // Unfocus
    }
    ctx.ecx = over;
    kernel::CallGuest(ctx, X86_MEM32(X86_MEM32(over) + 0x0C), {});  // Focus
    ctx = saved;
    if (X86_MEM32(page + kPageFocus) != over) {
        static bool told = false;
        if (!told) LOGR("menus: the page did not take the focus itself; set");
        told = true;
        X86_MEM32(page + kPageFocus) = over;
    }
}
