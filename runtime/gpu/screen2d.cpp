#include "gpu/screen2d.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <bit>
#include <cmath>
#include <cstring>
#include <numeric>
#include <unordered_map>
#include <vector>

#include "app/app.h"
#include "core/log.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"
#include "kernel/kernel.h"
#include "xdk/d3d8.h"

namespace gpu::screen2d {

namespace {

std::atomic<uint64_t> g_frames{0};   // presents so far
std::atomic<int> g_trace{0};         // frames left to log the decisions of
std::atomic<int> g_dump{0};  // DumpDraws: frames left to log every canvas draw's texture and box
uint64_t g_draw_texture = 0;  // SetDrawTexture: the draw being classified, its stage 0 texture's key
std::atomic<uint64_t> g_last3d{0};   // g_frames + 1 at the last 3D draw, 0 for none
constexpr uint64_t kHold = 10;       // frames a 3D frame's shape outlasts it: a loading frame does not flicker 4:3
// ... and no longer than this: a checkpoint's loading screen presents slowly, and ten of its frames held it 16:9 for
// about a second (user, 2026-11-13)
constexpr uint64_t kHoldMs = 250;
std::atomic<uint64_t> g_last3d_ms{0};  // SteadyMs at the last 3D draw
// a frame with no 3D yet that drew a 2D layer over the whole screen (a loading screen's): g_frames + 1 of it. Such a
// frame is 2D at once, the hold aside: a checkpoint's first loading frame came within it and stayed up stretched
// 16:9 for the second the load took (user, 2026-11-13)
std::atomic<uint64_t> g_full2d{0};
// SetMenuFrame: the game says a menu is up, 3D or not. Taken from the frame the game was recording when it said so:
// the render thread draws a frame behind the title, and read at once the pause menu's shape came a frame early (the
// last play frame shown 4:3, its widened 3D squeezed) and left one late (the first play frame stretched; user,
// 2026-12-09). Packed: bit 0 now, bit 1 before, the rest the title's frame (d3d::Presents) it holds from
std::atomic<uint64_t> g_menu_frame{0};
uint64_t SteadyMs() {
    using namespace std::chrono;
    return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// a 4:3 shape's width on the wide frame (0.75 on 16:9) and the HUD's side anchors' reach: app::Narrow, app::HudExtent
constexpr float kFill = 0.85f;       // a draw this share of the width across still fills it
constexpr size_t kMaxGroups = 1500;  // more pieces than this are placed as one

struct Box {
    float x0, y0, x1, y1;
};

uint32_t Find(std::vector<uint32_t>& parent, uint32_t i) {
    while (parent[i] != i) i = parent[i] = parent[parent[i]];
    return i;
}

// A canvas element is several draws in a row (a box as a 3x3 grid, then its text, letter by letter): they move
// together. The HUD's elements overlap in their 4:3 layout (the subtitle box spans the width behind the ammo panel and
// compass), so place alone cannot group them; draw order can. Each frame's canvas draws (clip space boxes, render
// thread) are cut into runs, a draw that touches the run so far joining it; the next frame places the draw at the
// same position in the order, where its box still matches, by its run's centre. A changed layout is placed draw by
// draw for its first frame.
// A draw is matched to last frame's by its box, not its place in the order: text typed out letter by letter adds
// draws each frame. A draw with no match that touches the run being drawn joins it at once.
//
// 2D that follows the world (a name over a soldier's head, the sun's flare) is placed by the game on its 4:3 frame
// from a 3D position: on the 16:9 frame it belongs where the 3D view puts that position, narrowed about the centre,
// whatever third it is in. Anchored by its third it jumped from one side's anchor to another as it crossed a third.
// It is told from the HUD by moving: a draw with no match last frame, the same size as one of last frame's a little
// way off, is the same thing moved; its run is centred from then on (and while it stands still, matched by its box).
struct Last {
    Canvas anchor;
    bool world;  // follows the world: centred
};
std::vector<Box> g_drawn;                          // this frame's canvas draws in order
std::vector<bool> g_drawn_world;                   // each one found to follow the world
std::vector<bool> g_drawn_added;                   // each one light added (Additive): a flare's piece
std::unordered_map<uint64_t, Last> g_last;         // last frame's, by box, the anchor of each one's run
std::vector<Box> g_last_boxes;                     // last frame's, for finding a moved one
constexpr float kSameSize = 0.004f;                // clip space: a box this close in width and height is the same
constexpr float kMoved = 0.2f;                     // ... and moved, this near (a turn's worth in a frame)
// this frame so far: any canvas draw yet, the first was across the screen (the dimmed layer of a pause menu or
// briefing over the 3D view: the frame is a menu, all of it kept 4:3 about the centre), the run being drawn
bool g_any = false, g_menu = false, g_in_run = false;
// A menu frame stays one: last frame was a menu, so this one is from its first draw, kept if a draw across the screen
// comes at all (the mission end screen sometimes drew another piece first, and taken for the HUD its text in the left
// third went to the left edge, the line broken up; user, 2026-11-13). No draw across: the menu is over.
// Held only while a band shows (across, not down the whole screen): play draws a full screen layer every frame after
// a cutscene (its fade), which held the menu on and bunched the HUD into the middle (user, 2026-11-13).
bool g_menu_last = false, g_menu_held = false, g_across = false, g_across_first = false, g_band = false;
bool g_full_first = false, g_corner = false;  // the first draw a full screen layer; a piece of the HUD's corners
bool g_briefing_last = false;  // last frame: begun by a full screen layer, no HUD corner piece (a briefing)
bool g_big = false, g_big_last = false;  // a piece half the screen or more each way (a briefing's map picture)
Box g_run{};
Canvas g_run_anchor = Canvas::Centre;
// Placed piece by piece (canvas_runs off): this frame's panels so far (a piece of some size wholly on the screen, a
// dialog's box) and where each went. A piece drawn later wholly inside one goes with it: a tip box's short last line
// ("your HUD.") sat left of the middle and went to the left edge, out of its box (Ghost Recon 2; user, 2026-11-21).
// Kept under half the screen's height: the layer behind GR2's HUD that grows past the top and bottom is not one
struct Panel {
    Box box;
    Canvas anchor;
};
std::vector<Panel> g_panels;
// canvas_split games: this frame's wide centred boxes so far (Rainbow Six 3's tutorial dialog, its frame drawn in a
// split draw). A small draw just under or over one, within its width, goes with it: the skip prompt under the dialog,
// a draw of its own 0.021 below the box (past kGapY), was taken by its third to the right edge whenever the
// controller picture (whose batch it otherwise joins) was not up (F9 trace, user, 2026-12-09)
std::vector<Box> g_centred;
constexpr float kCentredWide = 0.5f, kHangGap = 0.1f;

void NoteCentred(const Box& b) {
    if (app::kGame.canvas_split && b.x1 - b.x0 >= kCentredWide && g_centred.size() < 64) g_centred.push_back(b);
}

bool HangsFromCentred(const Box& b) {
    if (!app::kGame.canvas_split) return false;
    for (const Box& p : g_centred) {
        float gap = std::max(p.y0 - b.y1, b.y0 - p.y1);
        if (b.x0 >= p.x0 - 0.02f && b.x1 <= p.x1 + 0.02f && gap >= 0 && gap <= kHangGap) return true;
    }
    return false;
}
// clip space (the frame is 2 across): a run takes a draw this near it, a word space across, touching up and down
constexpr float kGapX = 0.06f, kGapY = 0.02f;

bool Touches(const Box& p, const Box& q) {
    return q.x0 <= p.x1 + kGapX && p.x0 <= q.x1 + kGapX && q.y0 <= p.y1 + kGapY && p.y0 <= q.y1 + kGapY;
}

// canvas_split games: a big panel over the 3D view (half the screen or more each way, not across it: Rainbow Six 3's
// inventory wheel) is a group of its own. Its box overlaps the HUD's corner panels, drawn after it, and joined into one
// run as wide as the screen they all went to the middle while it was up (user, 2026-12-11)
bool BigPanel(const Box& b) {
    float w = b.x1 - b.x0, h = b.y1 - b.y0;
    return app::kGame.canvas_split && w >= 0.5f && h >= 0.5f && w < 2 * kFill;
}

Box Join(const Box& p, const Box& q) {
    return {std::min(p.x0, q.x0), std::min(p.y0, q.y0), std::max(p.x1, q.x1), std::max(p.y1, q.y1)};
}

// a box to 1/400 of the frame, as a key
uint64_t BoxKey(const Box& b) {
    auto q = [](float v) { return uint64_t(uint16_t(int16_t(std::lround(v * 200)))); };
    return q(b.x0) | q(b.y0) << 16 | q(b.x1) << 32 | q(b.y1) << 48;
}

Canvas AnchorOf(const Box& b) {
    float centre = (b.x0 + b.x1) * 0.5f, side = app::kGame.canvas_side;  // clip space, from the middle
    return centre < -side ? Canvas::Left : centre > side ? Canvas::Right : Canvas::Centre;
}

void GroupDrawn() {
    size_t n = g_drawn.size();
    g_last.clear();
    for (size_t start = 0; start < n;) {
        Box run = g_drawn[start];
        bool world = g_drawn_world[start];
        bool added = g_drawn_added[start];
        size_t end = start + 1;
        for (; end < n && !BigPanel(run) && !BigPanel(g_drawn[end]) && Touches(run, g_drawn[end]); end++) {
            run = Join(run, g_drawn[end]);
            world = world || g_drawn_world[end];
            added = added || g_drawn_added[end];
        }
        // A group in a bottom corner is the HUD's own (the radar, the ammo): never the world's, whatever moved. The radar
        // shifting as the binoculars or night vision came up was taken for a world following piece, centred, and kept so
        // (in the 4:3 middle until a scope was used; user, 2026-11-18). By group: the subtitle box's pieces sit as low
        // and as wide, but join across the screen. Light added (a flare) keeps its own rule
        float cx = (run.x0 + run.x1) * 0.5f, cy = (run.y0 + run.y1) * 0.5f;
        if (world && !added && cy < -0.4f && std::abs(cx) > 1.0f / 3) world = false;
        Last last{world ? Canvas::Centre : AnchorOf(run), world};
        for (size_t i = start; i < end; i++) g_last[BoxKey(g_drawn[i])] = last;
        start = end;
    }
    g_last_boxes.swap(g_drawn);
    g_drawn.clear();
    g_drawn_world.clear();
    g_drawn_added.clear();
    if (g_menu_held && g_across && !g_across_first) {
        static int told = 0;
        if (told++ < 20) LOGR("2d: a menu frame began with another draw; kept a menu (%d)", told);
    }
    // or a frame begun by a full screen layer with nothing in the corners: a briefing over its backdrop, not night
    // vision or a scope over play, whose HUD (ammo, compass) sits in the corners, hidden or not (user, 2026-11-15)
    g_briefing_last = g_full_first && !g_corner;
    g_big_last = g_big;
    g_big = false;
    g_menu_last = (g_menu && g_band) || g_briefing_last;
    g_any = g_menu = g_in_run = g_menu_held = g_across = g_across_first = g_band = g_full_first = g_corner = false;
    g_panels.clear();
    g_centred.clear();
}

// a box new this frame that is one of last frame's moved a little: it follows the world
bool Moved(const Box& b) {
    float w = b.x1 - b.x0, h = b.y1 - b.y0;
    for (const Box& o : g_last_boxes) {
        if (std::abs((o.x1 - o.x0) - w) > kSameSize || std::abs((o.y1 - o.y0) - h) > kSameSize) continue;
        float dx = std::abs(o.x0 - b.x0), dy = std::abs(o.y0 - b.y0);
        if (dx + dy > 0.001f && dx <= kMoved && dy <= kMoved) return true;
    }
    return false;
}

// One element of a 3D frame's 2D, its box in clip space (y up), as it comes in the order: where it goes. Both kinds
// of 2D come through here in draw order, canvas draws and screen space ones (a briefing's text is a draw a letter).
// additive (blended, the destination added in full): a lens flare's pieces
bool Additive(const State& s) { return s.simple[kMBlendEnable / 4] && s.simple[kMDestBlend / 4] == 1; }

// additive: the draw is light added (Additive). One that follows the world is placed where the game put it: the flare
// is placed through the camera's projection, already widened, so narrowing it again set the sun's core apart from the
// sun (two suns); name tags, placed by the game's own 4:3 sums, are narrowed
Canvas Decide(const Box& b, bool hide, bool wide, bool additive, bool textured) {
    bool first = !g_any;
    g_any = true;
    bool across = b.x1 - b.x0 >= 2 * kFill;
    uint64_t frame = g_frames.load() + 1;
    if (across && b.y1 - b.y0 >= 2 * kFill && g_last3d.load() != frame) g_full2d.store(frame);
    if (first && !across && g_menu_last) g_menu = g_menu_held = true;  // last frame's menu, until shown otherwise
    // a pause menu's panel (canvas_inset_menu): nearly the whole screen but inset from its edges, unlike a fade or a
    // full screen pass. The menu is kept 4:3 in the middle, the panel with it (Ghost Recon 2, 2026-11-19)
    // inset on all four sides: Ghost Recon 2 draws a layer behind its HUD that grows with moving and stance and runs
    // past the top and bottom; taken for the menu at 1.7 wide, it sent the whole HUD to the middle (user, 2026-11-19)
    bool inset = b.x0 > -1 && b.x1 < 1 && b.y0 > -1 && b.y1 < 1;
    if (app::kGame.canvas_inset_menu && across && inset && b.y1 - b.y0 >= 2 * kFill && b.x1 - b.x0 < 1.95f) {
        g_menu = true;
        if (g_trace.load() > 0) LOGR("2d trace: %.3f,%.3f-%.3f,%.3f inset panel: a menu", b.x0, b.y0, b.x1, b.y1);
        return wide ? Canvas::Centre : Canvas::Keep;
    }
    // a band across that stops short of the screen's sides (canvas_inset_menu games): a panel's rows, 4:3 with the
    // panel, not a fade. Ghost Recon 2's scoreboard rows (0.86 of the width) were stretched past its box (user,
    // 2026-11-21)
    // (on the screen up and down too: the layer behind the HUD that grows past the top and bottom stays as it was)
    if (across && app::kGame.canvas_inset_menu && wide && b.x0 > -0.97f && b.x1 < 0.97f && b.y0 > -1 && b.y1 < 1) {
        if (g_trace.load() > 0) LOGR("2d trace: %.3f,%.3f-%.3f,%.3f inset band: centred", b.x0, b.y0, b.x1, b.y1);
        if (hide && !g_menu) return Canvas::Hide;
        return Canvas::Centre;
    }
    if (across) {  // across the screen: fades, flashes, overlays still fill it
        // a band (across, not down the whole screen) later in the frame starts a menu too: the death screen's subtitle
        // (the HUD's, its 9-slice pieces each short of the width) came first. A full screen layer (a flash, a fade, a
        // scope) does not: the HUD drawn after it stays the HUD
        // (an effect's band, GameInfo::canvas_effect_textures, is not one: drawn across as it is)
        bool effect = false;
        for (const uint64_t* t = app::kGame.canvas_effect_textures; t && *t && !effect; t++) effect = *t == g_draw_texture;
        // a line (under 0.02 of the clip height: split screen's divider between the views, 0.008) is not one: it began a
        // menu every frame, which kept each view's HUD bunched in the middle (Black Arrow, F9, user, 2026-12-14)
        bool line = b.y1 - b.y0 < 0.02f;
        bool band = b.y1 - b.y0 < 2 * kFill && !effect && !line;
        if (band) g_band = true;
        if (app::kGame.canvas_band_menu && !first && band && !g_menu) {
            g_menu = true;
            static int told = 0;
            if (told++ < 10) LOGR("2d: a band across the screen began a menu: %.3f,%.3f-%.3f,%.3f", b.x0, b.y0, b.x1, b.y1);
        }
        // the first draw starting a menu only as a band: a full screen layer first is night vision, a scope or
        // binoculars over play (it had kept the HUD 4:3 and shown it with Hide HUD on; user, 2026-11-15)
        // A full screen layer first keeps last frame's menu going: the briefing's backdrop, under the map's band (its
        // tunnel picture went 16:9 and 4:3 by turns; user, 2026-11-15)
        if (app::kGame.canvas_band_menu && first && (band || g_menu_last)) g_menu = g_across_first = true;
        if (first && !band) g_full_first = true;
        g_across = true;
        // a briefing's full screen layer is its map board (frame and grid): 4:3 in the middle with the map on it, the
        // room around it still 16:9. Stretched, the board did not line up with its map (user, 2026-11-18)
        // A picture: a fade (plain colour, the HUD hidden in a cutscene) still covers the whole screen
        // and with the map picture on it last frame: a cutscene's letterbox is a picture too, with nothing big on it
        bool board = first && !band && g_briefing_last && g_big_last && textured;
        if (g_trace.load() > 0)
            LOGR("2d trace: %.3f,%.3f-%.3f,%.3f (%.3fx%.3f) across, texture %016llx%s%s", b.x0, b.y0, b.x1, b.y1,
                 b.x1 - b.x0, b.y1 - b.y0, (unsigned long long)g_draw_texture, g_menu ? ", menu" : "", board ? ", briefing board" : "");
        if (board) return wide ? Canvas::Spread : Canvas::Keep;
        return Canvas::Keep;
    }
    // a piece in a corner (the HUD's ammo or compass), seen hidden or not (EndFrame)
    // reaching the side of the screen low down: the ammo's and the radar's frames do; a briefing's subtitle, starting far left
    // and low, had counted as a corner piece by its middle, and the briefing as play (its map stretched; 2026-11-18)
    if ((b.x0 <= -0.98f || b.x1 >= 0.98f) && b.y0 + b.y1 < -0.8f) g_corner = true;
    // or a sizeable piece low at a side (the radar's circle): with night vision or binoculars up the HUD has no frames to
    // reach the side, and the frame went 4:3 as a briefing (user, 2026-11-18). A subtitle's letters are small
    if (b.x1 - b.x0 >= 0.1f && b.y1 - b.y0 >= 0.15f && std::abs(b.x0 + b.x1) > 0.8f && b.y0 + b.y1 < -0.8f) g_corner = true;
    if (b.x1 - b.x0 >= 0.5f && b.y1 - b.y0 >= 0.5f) g_big = true;
    if (g_menu) return wide ? Canvas::Centre : Canvas::Keep;  // a menu over the 3D view: as made, hidden or not
    if (hide) return Canvas::Hide;
    if (!wide) return Canvas::Keep;
    // the same draw last frame: its run's anchor; new, touching the run being drawn: that run's; new and moved: it
    // follows the world, centred; else its own
    Canvas anchor;
    bool world = false;
    auto last = g_last.find(BoxKey(b));
    bool joins = g_in_run && !BigPanel(g_run) && !BigPanel(b) && Touches(g_run, b);
    const float box[4] = {b.x0, b.y0, b.x1, b.y1};
    int said = app::kGame.canvas_place ? app::kGame.canvas_place(box, nullptr) : app::kPlaceNone;
    if (said != app::kPlaceNone) {  // the game's say (GameInfo::canvas_place)
        anchor = said == app::kPlaceLeft ? Canvas::Left : said == app::kPlaceRight ? Canvas::Right : Canvas::Centre;
    } else if (!app::kGame.canvas_runs) {
        anchor = AnchorOf(b);  // each piece by its own middle, no grouping or memory
        bool inside = false;
        for (auto p = g_panels.rbegin(); p != g_panels.rend() && !inside; ++p) {
            const Box& q = p->box;
            inside = b.x0 >= q.x0 && b.x1 <= q.x1 && b.y0 >= q.y0 && b.y1 <= q.y1;
            if (inside) anchor = p->anchor;
        }
        bool on_screen = b.x0 > -1 && b.x1 < 1 && b.y0 > -1 && b.y1 < 1;
        if (!inside && on_screen && b.x1 - b.x0 >= 0.3f && b.y1 - b.y0 >= 0.1f && b.y1 - b.y0 < 1.0f)
            g_panels.push_back({b, anchor});
    } else if (last != g_last.end()) {
        anchor = last->second.anchor;
        world = last->second.world;
    } else if (additive && app::kGame.canvas_world) {
        // new light added over the 3D view (a lens flare's piece) follows the world from its first frame: as a new
        // piece placed by its third it was narrowed for that frame (the sun coming into view, or a fast turn moving a
        // piece past kMoved), a second sun flashing apart from the first (user, 2026-11-13)
        anchor = Canvas::Centre;
        world = true;
    } else if (joins) {
        anchor = g_run_anchor;
    } else if (app::kGame.canvas_world && Moved(b)) {
        anchor = Canvas::Centre;
        world = true;
    } else {
        anchor = AnchorOf(b);
    }
    // under or over the dialog (canvas_split): centred with it, kept so next frame (as a world following piece is)
    if (anchor != Canvas::Centre && !world && HangsFromCentred(b)) {
        anchor = Canvas::Centre;
        world = true;
        if (g_trace.load() > 0) LOGR("2d trace: %.3f,%.3f-%.3f,%.3f hangs from a centred box", b.x0, b.y0, b.x1, b.y1);
    }
    if (anchor == Canvas::Centre) NoteCentred(b);
    if (g_drawn.size() < kMaxGroups) {
        g_drawn.push_back(b);
        g_drawn_world.push_back(world);
        g_drawn_added.push_back(additive);
    }
    if (g_trace.load() > 0)
        LOGR("2d trace: %.3f,%.3f-%.3f,%.3f (%.3fx%.3f) texture %016llx %s%s", b.x0, b.y0, b.x1, b.y1, b.x1 - b.x0,
             b.y1 - b.y0, (unsigned long long)g_draw_texture, anchor == Canvas::Left ? "left" : anchor == Canvas::Right ? "right" : "centre",
             world ? (additive ? " world, additive: kept" : " world") : last != g_last.end() ? " same" : joins ? " joins" : " new");
    g_run = joins ? Join(g_run, b) : b;
    if (!joins) g_run_anchor = anchor;
    g_in_run = true;
    if (world && additive) return Canvas::Keep;
    return anchor;
}

}  // namespace

namespace {
std::atomic<uint32_t> g_host_w{0}, g_host_h{0}, g_host_samples{1};
}  // namespace
void SetHostTarget(uint32_t w, uint32_t h, uint32_t samples) { g_host_w = w, g_host_h = h, g_host_samples = samples; }
uint32_t HostSamples() { return g_host_samples.load(); }
bool HostTarget(float& w, float& h) {
    w = float(g_host_w.load()), h = float(g_host_h.load());
    return w > 0 && h > 0;
}

void Trace() { g_trace = 3; }
void DumpDraws() { g_dump = 2; }

bool Tracing() { return g_trace.load() > 0; }

bool Wanted() { return app::kGame.screen_2d && (app::Widescreen() || app::Get().hide_hud); }

void Note3D() {
    g_last3d.store(g_frames.load() + 1, std::memory_order_relaxed);
    g_last3d_ms.store(SteadyMs(), std::memory_order_relaxed);
}

void EndFrame() {
    if (g_dump.load() > 0) {
        LOGR("2d dump: frame end");
        g_dump.fetch_sub(1);
    }
    if (g_trace.load() > 0) {
        LOGR("2d trace: frame end");
        g_trace.fetch_sub(1);
    }
    GroupDrawn();
    g_frames.fetch_add(1);
}

void SetMenuFrame(bool menu) {
    uint64_t was = g_menu_frame.load(), now_on = was & 1;
    if (now_on == uint64_t(menu)) return;
    // a menu closing holds 4:3 two frames more: the title's frame that says so drew its 3D through a projection made
    // before it knew (Rainbow Six 3: still 4:3, shown wide it stretched), and the next draws no 3D, only 2D (logged
    // per frame, every unpause alike; user, 2026-12-09)
    uint64_t from = uint64_t(d3d::Presents()) + (menu ? 0 : 2);
    g_menu_frame.store(uint64_t(menu) | now_on << 1 | from << 2);
}

// the game's menu flag for the frame being drawn
bool MenuFrame() {
    uint64_t m = g_menu_frame.load();
    // (more than a few frames ahead: the two counts went apart, a present without a Swap; take it now)
    uint64_t from = m >> 2, at = g_frames.load();
    return at >= from || from > at + 3 ? (m & 1) : (m & 2);
}

bool Frame3D() {
    if (MenuFrame()) return false;  // the game side: a menu, whatever it draws (a soldier model)
    uint64_t last = g_last3d.load(), now = g_frames.load() + 1;
    if (g_full2d.load() == now && last != now) return false;  // a full screen 2D layer and no 3D: a 2D screen
    return last && now - last <= kHold && SteadyMs() - g_last3d_ms.load() <= kHoldMs;
}

bool Place(const State& s, Assembled& out, int k) {
    if (!Frame3D()) return true;  // a menu or movie frame: shown 4:3 as made
    bool hide = app::Get().hide_hud, wide = app::Widescreen();
    if (!hide && !wide) return true;
    uint32_t n = out.vertex_count, regs = uint32_t(std::popcount(out.regs));
    if (!n || !regs) return true;
    auto x = [&](uint32_t v) -> float& { return out.vertices[(size_t(v) * regs + k) * 4]; };
    auto y = [&](uint32_t v) -> float& { return out.vertices[(size_t(v) * regs + k) * 4 + 1]; };

    // pieces: vertices joined by a primitive
    std::vector<uint32_t> parent(n);
    std::iota(parent.begin(), parent.end(), 0u);
    uint32_t per = out.topology == Topology::Triangles ? 3 : out.topology == Topology::Lines ? 2 : 1;
    const auto& ix = out.indices;
    for (size_t i = 0; i + per <= ix.size(); i += per)
        for (uint32_t j = 1; j < per; j++)
            if (ix[i] < n && ix[i + j] < n) parent[Find(parent, ix[i + j])] = Find(parent, ix[i]);

    std::vector<uint32_t> root_of(n), group_of_root(n, ~0u);
    std::vector<Box> boxes;
    for (uint32_t v = 0; v < n; v++) {
        uint32_t r = Find(parent, v);
        root_of[v] = r;
        if (group_of_root[r] == ~0u) {
            group_of_root[r] = uint32_t(boxes.size());
            boxes.push_back({x(v), y(v), x(v), y(v)});
        }
        Box& b = boxes[group_of_root[r]];
        b.x0 = std::min(b.x0, x(v));
        b.x1 = std::max(b.x1, x(v));
        b.y0 = std::min(b.y0, y(v));
        b.y1 = std::max(b.y1, y(v));
    }

    // groups: pieces that touch or nearly do (the letters of a line, an icon and its frame)
    float vx = float(s.viewport.x), vw = float(s.viewport.w), vh = float(s.viewport.h);
    float gap_x = vw * 0.02f, gap_y = vh * 0.02f;
    size_t pieces = boxes.size();
    std::vector<uint32_t> group(pieces);
    std::iota(group.begin(), group.end(), 0u);
    if (pieces > kMaxGroups) {
        std::fill(group.begin(), group.end(), 0u);
    } else {
        for (size_t a = 0; a < pieces; a++)
            for (size_t b = a + 1; b < pieces; b++) {
                const Box &p = boxes[a], &q = boxes[b];
                bool near = p.x0 <= q.x1 + gap_x && q.x0 <= p.x1 + gap_x && p.y0 <= q.y1 + gap_y && q.y0 <= p.y1 + gap_y;
                if (near) group[Find(group, uint32_t(b))] = Find(group, uint32_t(a));
            }
    }
    std::vector<Box> span(pieces, Box{1e30f, 1e30f, -1e30f, -1e30f});
    size_t groups = 0;
    for (size_t p = 0; p < pieces; p++) {
        if (Find(group, uint32_t(p)) == p) groups++;
        Box& g = span[Find(group, uint32_t(p))];
        g.x0 = std::min(g.x0, boxes[p].x0);
        g.x1 = std::max(g.x1, boxes[p].x1);
        g.y0 = std::min(g.y0, boxes[p].y0);
        g.y1 = std::max(g.y1, boxes[p].y1);
    }

    // one element (a letter, an icon): placed with the frame's other 2D, in clip space
    if (groups == 1) {
        const Box& g = span[Find(group, 0)];
        Box c{(g.x0 - vx) / vw * 2 - 1, 1 - (g.y1 - float(s.viewport.y)) / vh * 2, (g.x1 - vx) / vw * 2 - 1,
              1 - (g.y0 - float(s.viewport.y)) / vh * 2};
        Canvas d = Decide(c, hide, wide, Additive(s), s.textures[0] != 0);
        if (d == Canvas::Hide) return false;
        if (d == Canvas::Spread) {
            // the texture coordinates (FVF texture 0, register 9) spread about their middle by 4:3: the picture shown 4:3
            // in the middle, its edge texels carried out to the sides, with the texture clamped (else as before)
            constexpr uint32_t kTex0 = 9, kClamp = 3;
            if (!(out.regs & (1u << kTex0)) || s.tss[0][kTssAddressU] != kClamp) {
                static int told = 0;
                if (told++ < 8)
                    LOGR("2d: briefing board not spread: texture 0 coordinates %s, address U %u", (out.regs & (1u << kTex0)) ? "in" : "missing",
                         s.tss[0][kTssAddressU]);
                return true;
            }
            static int spread_told = 0;
            if (spread_told++ < 3) LOGR("2d: briefing board spread to 4:3 in the middle");
            uint32_t t = uint32_t(std::popcount(uint32_t(out.regs) & ((1u << kTex0) - 1)));
            auto u = [&](uint32_t v) -> float& { return out.vertices[(size_t(v) * regs + t) * 4]; };
            float u0 = u(0), u1 = u(0);
            for (uint32_t v = 1; v < n; v++) {
                u0 = std::min(u0, u(v));
                u1 = std::max(u1, u(v));
            }
            float mid = (u0 + u1) * 0.5f;
            const float kn = app::Narrow();
            for (uint32_t v = 0; v < n; v++) u(v) = mid + (u(v) - mid) / kn;
            return true;
        }
        if (d != Canvas::Left && d != Canvas::Centre && d != Canvas::Right) return true;
        // x' = to + (x - from) k: the anchor's own place (a side or the middle) to where it goes (HudExtent: the sides
        // come in on an ultrawide frame with the HUD kept 16:9)
        const float kn = app::Narrow(), e = app::HudExtent();
        float a = d == Canvas::Left ? -1.0f : d == Canvas::Right ? 1.0f : 0.0f;
        float from = vx + vw / 2 * (1 + a), to = vx + vw / 2 * (1 + a * e);
        for (uint32_t v = 0; v < n; v++) x(v) = to + (x(v) - from) * kn;
        return true;
    }
    // several (a batched layer): each group placed by itself
    if (hide && !g_menu) return false;
    if (!wide) return true;

    // each group narrowed about its anchor: the screen side it sits nearer, or the centre
    std::vector<float> anchor(pieces, 0), target(pieces, 0);  // each group's anchor, and where it goes (HudExtent)
    const float kn = app::Narrow(), e = app::HudExtent();
    std::vector<bool> keep(pieces, false);
    for (size_t p = 0; p < pieces; p++) {
        if (Find(group, uint32_t(p)) != p) continue;
        const Box& g = span[p];
        if (g.x1 - g.x0 >= vw * kFill) {
            keep[p] = true;
            continue;
        }
        float centre = (g.x0 + g.x1) * 0.5f - vx;
        float a = g_menu ? 0.0f : centre < vw / 3 ? -1.0f : centre > vw * 2 / 3 ? 1.0f : 0.0f;
        anchor[p] = vx + vw / 2 * (1 + a);
        target[p] = vx + vw / 2 * (1 + a * e);
    }
    for (uint32_t v = 0; v < n; v++) {
        uint32_t g = Find(group, group_of_root[root_of[v]]);
        if (keep[g]) continue;
        x(v) = target[g] + (x(v) - anchor[g]) * kn;
    }
    return true;
}

namespace {

// D3D8 transform numbers, as State keeps them
constexpr size_t kWorld = 256, kView = 2, kProjection = 3;

void Mul(const float* a, const float* b, float* out) {
    for (int r = 0; r < 4; r++)
        for (int c = 0; c < 4; c++) {
            float v = 0;
            for (int k = 0; k < 4; k++) v += a[r * 4 + k] * b[k * 4 + c];
            out[r * 4 + c] = v;
        }
}

float g_tag_pivot = 0;        // the last Tag piece's middle (TagPivot)

// the draw's texture coordinates (the first input register after the position holding floats, its first two),
// their box (u0, v0, u1, v1); false when none is read
bool TexCoordBox(const Assembled& a, float uv[4]) {
    uint32_t n = a.vertex_count;
    if (!n) return false;
    for (int reg = 1; reg < 16; reg++) {
        if (!(a.regs >> reg & 1)) continue;
        float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
        bool ok = true;
        if (!a.vertices.empty()) {
            uint32_t regs = uint32_t(std::popcount(a.regs));
            uint32_t slot = uint32_t(std::popcount(uint32_t(a.regs) & ((1u << reg) - 1)));
            for (uint32_t v = 0; v < n; v++)
                for (int i = 0; i < 2; i++) {
                    float f = a.vertices[(size_t(v) * regs + slot) * 4 + i];
                    lo[i] = std::min(lo[i], f);
                    hi[i] = std::max(hi[i], f);
                }
        } else {
            const VertexElement& e = a.elements[size_t(reg)];
            const VertexBuffer& b = a.buffers[e.buffer];
            bool floats = e.format == 2 || e.format == 6 || e.format == 16;
            if (!b.src || !floats || !b.stride) continue;
            for (uint32_t v = 0; v < n && ok; v++) {
                size_t at = size_t(v) * b.stride + e.offset;
                if (at + 8 > b.bytes) {
                    ok = false;
                    break;
                }
                float f[2];
                std::memcpy(f, b.src + at, 8);
                for (int i = 0; i < 2; i++) {
                    lo[i] = std::min(lo[i], f[i]);
                    hi[i] = std::max(hi[i], f[i]);
                }
            }
        }
        // texture coordinates: within the texture (a colour register reads as something else)
        if (!ok || lo[0] < -0.01f || lo[1] < -0.01f || hi[0] > 1.01f || hi[1] > 1.01f) continue;
        uv[0] = lo[0];
        uv[1] = lo[1];
        uv[2] = hi[0];
        uv[3] = hi[1];
        return true;
    }
    return false;
}

// the draw's position element, as three floats a vertex; false when it is in another form
bool Positions(const Assembled& a, std::vector<float>& xyz) {
    uint32_t n = a.vertex_count;
    if (!n || !(a.regs & 1)) return false;
    xyz.resize(size_t(n) * 3);
    if (!a.vertices.empty()) {
        uint32_t regs = uint32_t(std::popcount(a.regs));  // register 0 comes first
        for (uint32_t v = 0; v < n; v++)
            for (int i = 0; i < 3; i++) xyz[v * 3 + i] = a.vertices[size_t(v) * regs * 4 + i];
        return true;
    }
    const VertexElement& e = a.elements[0];
    const VertexBuffer& b = a.buffers[e.buffer];
    bool floats = e.format == 2 || e.format == 6 || e.format == 16;  // R32G32B32A32, R32G32B32, R32G32 _FLOAT
    if (!b.src || !floats || !b.stride) return false;
    uint32_t comps = e.format == 16 ? 2 : 3;
    for (uint32_t v = 0; v < n; v++) {
        size_t at = size_t(v) * b.stride + e.offset;
        if (at + comps * 4 > b.bytes) return false;
        float f[3] = {0, 0, 0};
        std::memcpy(f, b.src + at, comps * 4);
        for (int i = 0; i < 3; i++) xyz[v * 3 + i] = f[i];
    }
    return true;
}

}  // namespace

bool QuadsOrtho(const State& s) {
    if (!app::kGame.canvas_quads || (s.vs && !s.vs->program.empty())) return false;
    const auto& p = s.transforms[kProjection];
    return p[3] == 0 && p[7] == 0 && p[11] == 0 && p[15] == 1;
}

void HandQuads(const State& s, Assembled& out) {
    uint32_t n = out.vertex_count, regs = uint32_t(std::popcount(out.regs));
    if (!n || !regs || out.vertices.empty() || !(out.regs & 1) || out.topology != Topology::Triangles || out.strip) return;
    float wv[16], m[16];
    Mul(s.transforms[kWorld].data(), s.transforms[kView].data(), wv);
    Mul(wv, s.transforms[kProjection].data(), m);
    int uv = (out.regs >> 9 & 1) ? int(std::popcount(uint32_t(out.regs) & 0x1FFu)) * 4 : -1;
    app::kGame.canvas_quads(out.vertices.data(), n, regs * 4, uv, out.indices.data(), uint32_t(out.indices.size()), m);
}

bool SplitOrtho(const State& s) {
    if (!app::kGame.canvas_split || !app::kGame.screen_2d || (s.vs && !s.vs->program.empty())) return false;
    if (!app::Widescreen() || app::Get().hide_hud) return false;
    const auto& p = s.transforms[kProjection];
    if (!(p[3] == 0 && p[7] == 0 && p[11] == 0 && p[15] == 1)) return false;
    return Frame3D();  // a menu or movie frame stays 4:3 as made
}

bool PlaceOrtho(const State& s, Assembled& out) {
    uint32_t n = out.vertex_count, regs = uint32_t(std::popcount(out.regs));
    if (!n || !regs || out.vertices.empty() || !(out.regs & 1)) return false;
    float wv[16], m[16];
    Mul(s.transforms[kWorld].data(), s.transforms[kView].data(), wv);
    Mul(wv, s.transforms[kProjection].data(), m);
    // clip x from the position's x alone (no turn), so moving x moves the piece across and nothing else
    if (m[0] == 0 || std::fabs(m[4]) > 1e-6f * std::fabs(m[0]) || std::fabs(m[8]) > 1e-6f * std::fabs(m[0])) return false;
    auto pos = [&](uint32_t v) { return &out.vertices[size_t(v) * regs * 4]; };  // register 0 first
    std::vector<float> cx(n), cy(n), cw(n);
    for (uint32_t v = 0; v < n; v++) {
        const float* q = pos(v);
        cw[v] = q[0] * m[3] + q[1] * m[7] + q[2] * m[11] + m[15];
        if (cw[v] == 0) return false;
        cx[v] = (q[0] * m[0] + q[1] * m[4] + q[2] * m[8] + m[12]) / cw[v];
        cy[v] = (q[0] * m[1] + q[1] * m[5] + q[2] * m[9] + m[13]) / cw[v];
    }
    // pieces: vertices joined by a primitive
    std::vector<uint32_t> parent(n);
    std::iota(parent.begin(), parent.end(), 0u);
    uint32_t per = out.topology == Topology::Triangles ? 3 : out.topology == Topology::Lines ? 2 : 1;
    const auto& ix = out.indices;
    for (size_t i = 0; i + per <= ix.size(); i += per)
        for (uint32_t j = 1; j < per; j++)
            if (ix[i] < n && ix[i + j] < n) parent[Find(parent, ix[i + j])] = Find(parent, ix[i]);
    std::vector<uint32_t> piece_of(n), piece_of_root(n, ~0u);
    std::vector<Box> boxes;
    for (uint32_t v = 0; v < n; v++) {
        uint32_t r = Find(parent, v);
        if (piece_of_root[r] == ~0u) {
            piece_of_root[r] = uint32_t(boxes.size());
            boxes.push_back({cx[v], cy[v], cx[v], cy[v]});
        }
        piece_of[v] = piece_of_root[r];
        Box& b = boxes[piece_of[v]];
        b.x0 = std::min(b.x0, cx[v]);
        b.x1 = std::max(b.x1, cx[v]);
        b.y0 = std::min(b.y0, cy[v]);
        b.y1 = std::max(b.y1, cy[v]);
    }
    size_t pieces = boxes.size();
    if (pieces < 2 || pieces > kMaxGroups) return false;
    // groups: pieces that touch or nearly do (an icon and its frame, a line's letters), 2% of the screen apart
    constexpr float kGap = 0.04f;
    std::vector<uint32_t> group(pieces);
    std::iota(group.begin(), group.end(), 0u);
    for (size_t a = 0; a < pieces; a++)
        for (size_t b = a + 1; b < pieces; b++) {
            const Box &p = boxes[a], &q = boxes[b];
            if (p.x0 <= q.x1 + kGap && q.x0 <= p.x1 + kGap && p.y0 <= q.y1 + kGap && q.y0 <= p.y1 + kGap)
                group[Find(group, uint32_t(b))] = Find(group, uint32_t(a));
        }
    std::vector<Box> span(pieces, Box{1e30f, 1e30f, -1e30f, -1e30f});
    size_t groups = 0;
    for (size_t p = 0; p < pieces; p++) {
        uint32_t g = Find(group, uint32_t(p));
        if (g == p) groups++;
        span[g].x0 = std::min(span[g].x0, boxes[p].x0);
        span[g].x1 = std::max(span[g].x1, boxes[p].x1);
        span[g].y0 = std::min(span[g].y0, boxes[p].y0);
        span[g].y1 = std::max(span[g].y1, boxes[p].y1);
    }
    if (groups < 2) return false;  // one element: placed as a whole with the frame's other 2D (Classify)
    // each group narrowed about its anchor: the side whose third it is in, or the middle (as Place's batched layers)
    const float kn = app::Narrow(), e = app::HudExtent();
    std::vector<float> anchor(pieces, 0);
    std::vector<bool> keep(pieces, false);
    for (size_t p = 0; p < pieces; p++) {
        if (Find(group, uint32_t(p)) != p) continue;
        const Box& g = span[p];
        if (g.x1 - g.x0 >= 2 * kFill) {
            keep[p] = true;
            continue;
        }
        // where the element it sits on went last frame (the ammo panel's frame: left; the tutorial dialog's box: centre),
        // the largest one it overlaps. By its third alone the dialog's side pieces left the box for the screen's sides,
        // and the skip prompt under its corner went to the right edge (user, 2026-12-09). On nothing: centred, unless it
        // reaches a side of the screen. Overlaps, not touches: the prompt sits just under the box, and with three lines
        // of text the box's bottom came near enough to touch some draw anchored right, the prompt going right with it
        // Its middle over the element, not just an edge: a Custom Mission's team panel frame (-0.51..0.33, in the same
        // draw as the left status panel) overlaps that panel's corner and went left with it, its contents centred
        // (user, 2026-12-10)
        float best = 0, mid = (g.x0 + g.x1) * 0.5f;
        Canvas on = g.x0 < -0.9f ? Canvas::Left : g.x1 > 0.9f ? Canvas::Right : Canvas::Centre;
        for (const Box& o : g_last_boxes) {
            float area = (o.x1 - o.x0) * (o.y1 - o.y0);
            bool over = o.x0 < g.x1 && g.x0 < o.x1 && o.y0 < g.y1 && g.y0 < o.y1 && o.x0 <= mid && mid <= o.x1;
            if (area <= best || !over || BigPanel(o)) continue;  // a big panel (the wheel) takes no HUD piece along
            auto it = g_last.find(BoxKey(o));
            if (it == g_last.end()) continue;
            best = area;
            on = it->second.anchor;
        }
        anchor[p] = g_menu ? 0.0f : on == Canvas::Left ? -1.0f : on == Canvas::Right ? 1.0f : 0.0f;
        if (anchor[p] == 0) NoteCentred(g);
        if (g_trace.load() > 0)
            LOGR("2d trace: split draw piece %.3f,%.3f-%.3f,%.3f %s", g.x0, g.y0, g.x1, g.y1,
                 keep[p] ? "kept" : anchor[p] < 0 ? "left" : anchor[p] > 0 ? "right" : "centre");
    }
    // A piece of a centred group whose own middle is over an element at a side goes with that element: the player's
    // health bar under the name, in the left status panel, touches the Custom Mission team panel's frame drawn with
    // it and went to the middle with the frame (user, 2026-12-10)
    std::vector<float> own(pieces, 0);
    std::vector<bool> has_own(pieces, false);
    for (size_t p = 0; p < pieces && !g_menu; p++) {
        uint32_t g = Find(group, uint32_t(p));
        if (keep[g] || anchor[g] != 0 || boxes[p].x1 - boxes[p].x0 >= span[g].x1 - span[g].x0) continue;
        const Box& b = boxes[p];
        float mid = (b.x0 + b.x1) * 0.5f, ymid = (b.y0 + b.y1) * 0.5f, best = 0;
        for (const Box& o : g_last_boxes) {
            float area = (o.x1 - o.x0) * (o.y1 - o.y0);
            if (area <= best || mid < o.x0 || mid > o.x1 || ymid < o.y0 || ymid > o.y1) continue;
            auto it = g_last.find(BoxKey(o));
            if (it == g_last.end()) continue;
            best = area;
            has_own[p] = it->second.anchor != Canvas::Centre;
            own[p] = it->second.anchor == Canvas::Left ? -1.0f : 1.0f;
        }
        if (has_own[p] && g_trace.load() > 0)
            LOGR("2d trace: split draw piece %.3f,%.3f-%.3f,%.3f goes %s with what it is over", b.x0, b.y0, b.x1, b.y1,
                 own[p] < 0 ? "left" : "right");
    }
    for (uint32_t v = 0; v < n; v++) {
        uint32_t g = Find(group, piece_of[v]);
        if (keep[g]) continue;
        float a = has_own[piece_of[v]] ? own[piece_of[v]] : anchor[g];
        // the game's say for this piece (GameInfo::canvas_place), which may move the vertex too: Rainbow Six 3's team
        // panel, joined to the player's panel or centred with its edge under that panel trimmed. Stretched to stay
        // joined, the frame made a long empty band across the bottom (user, 2026-12-10)
        if (app::kGame.canvas_place && !g_menu) {
            const Box& pb = boxes[piece_of[v]];
            const float box[4] = {pb.x0, pb.y0, pb.x1, pb.y1};
            float x = cx[v];
            int said = app::kGame.canvas_place(box, &x);
            if (x != cx[v]) {
                pos(v)[0] += (x - cx[v]) * cw[v] / m[0];
                cx[v] = x;
            }
            if (said != app::kPlaceNone) a = said == app::kPlaceLeft ? -1.0f : said == app::kPlaceRight ? 1.0f : 0.0f;
        }
        float to = a * e + (cx[v] - a) * kn;  // clip space x' = a e + (x - a) k
        pos(v)[0] += (to - cx[v]) * cw[v] / m[0];
    }
    if (g_trace.load() > 0) LOGR("2d trace: split draw: %zu pieces in %zu groups, each placed", pieces, groups);
    return true;
}

// a draw into part of a frame sized target (its viewport inside it): a HUD picture (Ghost Recon 2's weapon models,
// drawn in the ammo panel's and the weapon selector's boxes); false for passes into smaller targets (shadow maps)
bool SubViewport(const State& s, uint32_t& tw, uint32_t& th) {
    constexpr uint32_t kFrameW = 600, kFrameH = 440;
    SurfaceSize(s.rt, tw, th);
    if (tw < kFrameW || th < kFrameH) return false;
    const auto& v = s.viewport;
    // small: a cutscene draws its whole scene in a letterbox viewport, which as a picture was narrowed into the
    // middle with stale slices at the sides (user, 2026-11-19); the HUD's pictures are about 100 pixels across.
    // Under half the frame each way: a split screen's quarter (320 x 240, exactly half) is a player's whole view, and
    // as a picture its 3D was narrowed into the middle of its quarter, black at the sides (GR2 3-player, 2026-12-02)
    return v.w > 0 && v.h > 0 && v.w * 2 < tw && v.h * 2 < th;
}

bool ProgramCanvas(const State& s) {
    if (!app::kGame.screen_2d || !s.vs || s.vs->program.empty()) return false;
    if (s.canvas3d) return true;  // 3D a hook marked as part of the 2D
    uint32_t tw, th;
    if (app::kGame.canvas_program && SubViewport(s, tw, th)) return true;
    if (!app::kGame.canvas_program) return false;
    static thread_local std::unordered_map<uint64_t, bool> known;  // screen space, by program hash
    auto it = known.find(s.vs->hash);
    bool screen;
    if (it != known.end()) {
        screen = it->second;
    } else {
        screen = known[s.vs->hash] = ScreenSpaceProgram(s.vs->program);
        LOG_FIRST(16, "2d: vertex program %016llX %s", (unsigned long long)s.vs->hash, screen ? "screen space" : "3D");
    }
    return app::kGame.canvas_program(reinterpret_cast<const float(*)[4]>(s.vsc.data()), screen, nullptr, nullptr);
}

// a screen space program's draw (ProgramCanvas): its box through the game's mapping of v0 (GameInfo::canvas_program)
void SetDrawTexture(uint64_t key) { g_draw_texture = key; }

bool OrthoBox(const State& s, const Assembled& a, float box[4]) {
    static std::vector<float> xyz;  // the render thread alone
    if (!Positions(a, xyz)) return false;
    float wv[16], m[16];
    Mul(s.transforms[kWorld].data(), s.transforms[kView].data(), wv);
    Mul(wv, s.transforms[kProjection].data(), m);
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (size_t v = 0; v * 3 < xyz.size(); v++) {
        const float* p = &xyz[v * 3];
        float x = p[0] * m[0] + p[1] * m[4] + p[2] * m[8] + m[12], y = p[0] * m[1] + p[1] * m[5] + p[2] * m[9] + m[13];
        x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    }
    if (x0 > x1) return false;
    box[0] = x0, box[1] = y0, box[2] = x1, box[3] = y1;
    return true;
}
float TagPivot() { return g_tag_pivot; }

bool CanvasBox(const State& s, const Assembled& a, float box[4]) {
    // a fixed function draw (Rainbow Six 3 and Black Arrow's HUD): its orthographic box (split screen's key icons per
    // player needed it; Black Arrow, 2026-12-14)
    if (!s.vs || s.vs->program.empty()) return OrthoBox(s, a, box);
    if (!app::kGame.canvas_program || !ProgramCanvas(s)) return false;
    static std::vector<float> xyz;  // the render thread alone
    if (!Positions(a, xyz)) return false;
    bool screen = ScreenSpaceProgram(s.vs->program);
    const auto* vsc = reinterpret_cast<const float(*)[4]>(s.vsc.data());
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (size_t v = 0; v * 3 < xyz.size(); v++) {
        float v0[4] = {xyz[v * 3], xyz[v * 3 + 1], xyz[v * 3 + 2], 1}, clip[2];
        if (!app::kGame.canvas_program(vsc, screen, v0, clip)) continue;
        x0 = std::min(x0, clip[0]);
        x1 = std::max(x1, clip[0]);
        y0 = std::min(y0, clip[1]);
        y1 = std::max(y1, clip[1]);
    }
    if (x0 > x1) return false;
    box[0] = x0;
    box[1] = y0;
    box[2] = x1;
    box[3] = y1;
    return true;
}


void DumpDraw(const State& s, const Assembled& a) {
    static std::vector<float> xyz;
    if (!Positions(a, xyz) || !app::kGame.canvas_program) return;
    bool screen = ScreenSpaceProgram(s.vs->program);
    const auto* vsc = reinterpret_cast<const float(*)[4]>(s.vsc.data());
    float x0 = 1e30f, y0 = 1e30f, x1 = -1e30f, y1 = -1e30f;
    for (size_t v = 0; v * 3 < xyz.size(); v++) {
        float v0[4] = {xyz[v * 3], xyz[v * 3 + 1], xyz[v * 3 + 2], 1}, clip[2];
        if (!app::kGame.canvas_program(vsc, screen, v0, clip)) continue;
        x0 = std::min(x0, clip[0]), x1 = std::max(x1, clip[0]), y0 = std::min(y0, clip[1]), y1 = std::max(y1, clip[1]);
    }
    if (x0 > x1) return;
    float uv[4] = {0, 0, 0, 0};
    TexCoordBox(a, uv);
    // window heights: x from the middle (4:3 canvas: 4/3 heights across), y from the top
    LOGR("2d dump: texture %016llx at x %.3f..%.3f y %.3f..%.3f uv %.3f,%.3f-%.3f,%.3f verts %u",
         (unsigned long long)g_draw_texture, x0 * 2 / 3, x1 * 2 / 3, (1 - y1) / 2, (1 - y0) / 2, uv[0], uv[1], uv[2],
         uv[3], a.vertex_count);
}

Canvas ClassifyProgram(const State& s, const Assembled& a) {
    if (g_dump.load() > 0) DumpDraw(s, a);
    if (!Frame3D()) return Canvas::Keep;  // a menu frame, shown 4:3
    bool hide = app::Get().hide_hud, wide = app::Widescreen();
    if (!hide && !wide) return Canvas::Keep;
    // only into the frame: passes into smaller targets (bloom, tables) are effects, not 2D on the screen
    constexpr uint32_t kFrameW = 600, kFrameH = 440;
    uint32_t tw = 0, th = 0;
    if (SubViewport(s, tw, th)) {
        // a picture in a box of the frame: placed by its box (the viewport, clip space, y up)
        const auto& v = s.viewport;
        Box b{2.0f * v.x / tw - 1, 1 - 2.0f * (v.y + v.h) / th, 2.0f * (v.x + v.w) / tw - 1, 1 - 2.0f * v.y / th};
        if (g_trace.load() > 0) LOGR("2d trace: picture in viewport %u,%u %ux%u", v.x, v.y, v.w, v.h);
        Canvas c = Decide(b, hide, wide, Additive(s), s.textures[0] != 0);
        return c == Canvas::Spread ? Canvas::Keep : c;
    }
    if (tw < kFrameW || th < kFrameH || s.viewport.w < kFrameW || s.viewport.h < kFrameH) return Canvas::Keep;
    static std::vector<float> xyz;
    bool screen = ScreenSpaceProgram(s.vs->program);
    // 3D taken as 2D (a HUD's weapon model through its own camera; marked by a hook, or told by the game's matrix test)
    bool model = s.canvas3d || !screen;
    if (!Positions(a, xyz)) {
        if (g_trace.load() > 0) LOGR("2d trace: program draw, positions unreadable%s", model ? ", a 3D model" : "");
        if (hide) return Canvas::Hide;
        // a model with packed positions: with the 2D drawn just before it, its panel
        if (model) return g_in_run ? g_run_anchor : Canvas::Centre;
        return Canvas::Keep;
    }
    Box b{1e30f, 1e30f, -1e30f, -1e30f};
    const auto* vsc = reinterpret_cast<const float(*)[4]>(s.vsc.data());
    for (size_t v = 0; v * 3 < xyz.size(); v++) {
        float v0[4] = {xyz[v * 3], xyz[v * 3 + 1], xyz[v * 3 + 2], 1}, clip[2];
        if (s.canvas3d) {  // through the clip rows, hardware 0-3
            auto dot = [&](int r) { return v0[0] * vsc[r][0] + v0[1] * vsc[r][1] + v0[2] * vsc[r][2] + vsc[r][3]; };
            float w = dot(3);
            if (w <= 1e-6f) continue;
            clip[0] = dot(0) / w;
            clip[1] = dot(1) / w;
        } else if (!app::kGame.canvas_program(vsc, screen, v0, clip)) {
            continue;  // a vertex the game cannot place (behind its camera)
        }
        b.x0 = std::min(b.x0, clip[0]);
        b.x1 = std::max(b.x1, clip[0]);
        b.y0 = std::min(b.y0, clip[1]);
        b.y1 = std::max(b.y1, clip[1]);
    }
    if (b.x0 > b.x1) return Canvas::Keep;
    // judged by what shows: a piece far off the screen (Ghost Recon 2's markers for things behind or beside the
    // player, at x -12..-9) was as wide as a menu's band and sent the frame's HUD to the middle at some headings
    // (user, 2026-11-19); one wholly off it is left alone
    // A layer screen sized both ways is judged whole as before: the full screen passes (the frame's copy, its
    // effects) come out at 0..2 by this mapping, and clipped to 0..1 they were narrowed, each frame copying the last
    // narrowed one into stale slices at the sides (user, 2026-11-19)
    bool layer = b.x1 - b.x0 >= 2 * kFill && b.y1 - b.y0 >= 2 * kFill;
    Box seen = layer ? b : Box{std::max(b.x0, -1.0f), std::max(b.y0, -1.0f), std::min(b.x1, 1.0f), std::min(b.y1, 1.0f)};
    if (seen.x0 >= seen.x1 || seen.y0 >= seen.y1) {
        if (g_trace.load() > 0) LOGR("2d trace: %.3f,%.3f-%.3f,%.3f off the screen: kept", b.x0, b.y0, b.x1, b.y1);
        return Canvas::Keep;
    }
    // a piece the game places in the 3D view itself (GameInfo::canvas_tag): where the game put it (its position from the
    // widened camera is right across the 16:9 frame), its shape 4:3 about its own middle. Anchored like the HUD, an
    // objective marker slid sideways as the view turned (user, 2026-11-21)
    if (app::kGame.canvas_tag && wide && !layer) {
        float uv[4] = {0, 0, 0, 0}, box[4] = {b.x0, b.y0, b.x1, b.y1};
        TexCoordBox(a, uv);
        if (app::kGame.canvas_tag(g_draw_texture, uv, box)) {
            if (hide) return Canvas::Hide;
            // several pieces in one draw (Ghost Recon 2 draws its distant teammates' markers together): one pivot for
            // all pulled them toward their group's middle, off their targets (user, 2026-11-21). Drawn as the game
            // places them instead, each right where it belongs, only wider (the 16:9 stretch). One piece: 4:3 too.
            // (Compared live with centred, x 3/4, and narrowed about the group's middle: as drawn held best; user)
            if (a.vertex_count > 6) return Canvas::Keep;
            g_tag_pivot = (b.x0 + b.x1) * 0.5f;
            return Canvas::Tag;
        }
    }
    Canvas c = Decide(seen, hide, wide, Additive(s), s.textures[0] != 0);
    // a blended picture over the whole screen (Ghost Recon 2's scope ring): spread, its picture 4:3 in the middle and
    // its edge texels carried out to the sides (the renderer drops this for a render target read: the frame's copies
    // and effects); stretched, the ring was an oval (user, 2026-11-19)
    bool blended = s.simple[kMBlendEnable / 4] != 0;
    if (layer && g_trace.load() > 0) {
        uint32_t d[4];
        for (int i = 0; i < 4; i++) d[i] = s.textures[i] ? kernel::R32(s.textures[i] + 4) : 0;
        LOGR("2d trace: layer: blend %d src %X dst %X textures %08X %08X %08X %08X modes %08X screen space %d program %016llX",
             int(blended), s.simple[kMSrcBlend / 4], s.simple[kMDestBlend / 4], d[0], d[1], d[2], d[3], s.rs[kRsPsTextureModes], int(screen),
             (unsigned long long)s.vs->hash);
    }
    // a layer over the whole screen with a picture of its own in any stage (the scope: the frame, blurred and sharp,
    // mixed by a ring mask) is spread: the renderer reads its pictures, not the frame's copies, at 4:3 in the middle
    // a layer wider than the screen by 4/3 or more each way (the scope's picture at -1.43..1.42: the ring with its
    // reticle's arc and ticks, pieces of one sheet in one draw): narrowed about the middle like the HUD, it still
    // covers the screen, every piece kept 4:3 and the sides the scope's own body. Spread through its texture, the
    // ticks read other parts of the sheet (a stray dot by the reticle; user, 2026-11-19)
    if (layer && wide && b.x0 <= -1.04f && b.x1 >= 1.04f && (c == Canvas::Keep || c == Canvas::Spread)) {
        if (g_trace.load() > 0) LOGR("2d trace: layer wider than the screen: narrowed about the middle");
        return Canvas::Centre;
    }
    if (layer && wide && (c == Canvas::Keep || c == Canvas::Spread)) {
        if (g_trace.load() > 0) LOGR("2d trace: layer over the screen: spread its pictures");
        return Canvas::Spread;
    }
    return c == Canvas::Spread ? Canvas::Keep : c;
}

Canvas Classify(const State& s, const Assembled& a) {
    if (ProgramCanvas(s)) return ClassifyProgram(s, a);
    if (!app::kGame.screen_2d || a.pretransformed || (s.vs && !s.vs->program.empty())) return Canvas::Not;
    if (a.placed) return Canvas::Keep;  // its pieces each placed already (PlaceOrtho)
    const auto& p = s.transforms[kProjection];
    bool ortho = p[3] == 0 && p[7] == 0 && p[11] == 0 && p[15] == 1;
    if (!ortho) return Canvas::Not;
    if (!Frame3D()) return Canvas::Keep;  // a menu frame, shown 4:3
    bool hide = app::Get().hide_hud, wide = app::Widescreen();
    if (!hide && !wide) return Canvas::Keep;

    float wv[16], wvp[16];
    Mul(s.transforms[kWorld].data(), s.transforms[kView].data(), wv);
    Mul(wv, p.data(), wvp);
    static std::vector<float> xyz;
    if (!Positions(a, xyz)) return hide ? Canvas::Hide : Canvas::Keep;
    Box b{1e30f, 1e30f, -1e30f, -1e30f};
    for (size_t v = 0; v * 3 < xyz.size(); v++) {
        const float* q = &xyz[v * 3];
        float cx = q[0] * wvp[0] + q[1] * wvp[4] + q[2] * wvp[8] + wvp[12];
        float cy = q[0] * wvp[1] + q[1] * wvp[5] + q[2] * wvp[9] + wvp[13];
        float cw = q[0] * wvp[3] + q[1] * wvp[7] + q[2] * wvp[11] + wvp[15];
        if (cw == 0) continue;
        b.x0 = std::min(b.x0, cx / cw);
        b.x1 = std::max(b.x1, cx / cw);
        b.y0 = std::min(b.y0, cy / cw);
        b.y1 = std::max(b.y1, cy / cw);
    }
    if (b.x0 > b.x1) return Canvas::Keep;
    // Spread: the renderer draws it with a texture transform (D3D12Backend::Draw), the vertices being the title's own
    return Decide(b, hide, wide, Additive(s), s.textures[0] != 0);
}

void Narrow(Canvas anchor, float m[16]) {
    float a = anchor == Canvas::Left ? -1.0f : anchor == Canvas::Right ? 1.0f : 0.0f;
    // x' = k x + (e - k) a w, after m (e: the side anchors' reach, app::HudExtent; 1 the frame's sides)
    const float k = app::Narrow(), e = app::HudExtent();
    for (int r = 0; r < 4; r++) m[r * 4 + 0] = k * m[r * 4 + 0] + (e - k) * a * m[r * 4 + 3];
}

}  // namespace gpu::screen2d
