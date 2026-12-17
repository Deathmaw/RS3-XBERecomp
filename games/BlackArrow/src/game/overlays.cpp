// Full screen overlays remade from the player's own textures the first time they are seen (texturedumper::AddMaker),
// as a release cannot carry game data. After AARoaS's (optional\overlays.cpp, 2026-11-15).
//
// The scope (2026-12-09): zoomed, the game draws the scope as one full screen picture, texture ceb1900a228b2a76 at
// clip -1..1 both ways (F9 2d trace), stretched across 16:9 to an oval (the user). Remade with the picture in the
// middle (3/4 on 16:9; see Scope), so stretched across the wide frame it is round again: one image and group per
// wide shape (16:9, 16:10, 21:9, 32:9), the nearest one on while the frame is wide (mouse.cpp).
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "core/log.h"
#include "gpu/texturedumper.h"

namespace {

using Px = std::vector<uint8_t>;  // BGRA, rows packed

constexpr uint32_t kScale = 4;  // made at 4x: the squeezed picture keeps its detail

// bilinear, u and v in source pixels, u kept within [u0, u1]
void Sample(const uint8_t* s, uint32_t w, uint32_t h, float u, float v, float u0, float u1, uint8_t* out) {
    u = std::clamp(u, u0, u1);
    v = std::clamp(v, 0.0f, float(h - 1));
    int x0 = int(std::floor(u)), y0 = int(std::floor(v));
    int x1 = std::min(x0 + 1, int(u1 < float(w - 1) ? std::ceil(u1) : w - 1)), y1 = std::min(y0 + 1, int(h - 1));
    float fx = u - x0, fy = v - y0;
    for (int c = 0; c < 4; c++) {
        float a = s[(y0 * w + x0) * 4 + c] * (1 - fx) + s[(y0 * w + x1) * 4 + c] * fx;
        float b = s[(y1 * w + x0) * 4 + c] * (1 - fx) + s[(y1 * w + x1) * 4 + c] * fx;
        out[c] = uint8_t(std::lround(a * (1 - fy) + b * fy));
    }
}


// The scope for 16:9. Its texture (256x512) is the scope's left half, drawn once as is over the screen's left half
// and once mirrored over the right (the remade copy showed the ring's arc against its right edge, the middle of the
// screen). The game blends it with its alpha the other way round to AARoaS's (opaque where the lens is clear), so
// AARoaS's black sides came out clear, and put on both edges of the half they also lit a stripe down the middle
// (user screenshot, 2026-12-09). Here the half is squeezed toward its right edge, into a 4:3 frame's share (3/4 on 16:9;
// round across both halves), and the rest outside is the texture's own outer column carried out, so the sides are
// the scope's own edge
// one per wide shape (Num:Den): the half's share is a 4:3 frame's share of that width, (4/3) / (Num/Den)
template <int Num, int Den>
bool Scope(const uint8_t* s, uint32_t w, uint32_t h, Px& out, uint32_t& ow, uint32_t& oh) {
    ow = w * kScale;
    oh = h * kScale;
    out.assign(size_t(ow) * oh * 4, 0);
    uint32_t inner = uint32_t(std::lround(ow * (4.0 * Den) / (3.0 * Num))), side = ow - inner;
    for (uint32_t y = 0; y < oh; y++)
        for (uint32_t x = 0; x < ow; x++) {
            float u = x < side ? 0.0f : (x - side + 0.5f) * w / inner - 0.5f;
            Sample(s, w, h, u, (y + 0.5f) / kScale - 0.5f, 0, float(w - 1), &out[(size_t(y) * ow + x) * 4]);
        }
    return true;
}

// The P90's reflex sight, laid out as the scope (below) and squeezed the same way, but its sides are the world: the
// housing's outer column carried out drew a bar across the screen's bottom (its base reaches the 4:3 edge; user
// screenshot on 32:9, 2026-12-11). So outside the 4:3 frame it is the picture's top left corner, clear of the housing
template <int Num, int Den>
bool Reflex(const uint8_t* s, uint32_t w, uint32_t h, Px& out, uint32_t& ow, uint32_t& oh) {
    if (h != 2 * w) {  // not the half-optic layout: left as the game draws it
        LOGR("overlays: an optic %ux%u, not the half layout: not made", w, h);
        return false;
    }
    if (!Scope<Num, Den>(s, w, h, out, ow, oh)) return false;
    uint32_t inner = uint32_t(std::lround(ow * (4.0 * Den) / (3.0 * Num))), side = ow - inner;
    for (uint32_t y = 0; y < oh; y++)
        for (uint32_t x = 0; x < side; x++) std::copy(s, s + 4, &out[(size_t(y) * ow + x) * 4]);
    return true;
}
}  // namespace

// the textures by their pack keys (the hash of their bytes, size and format), seen in traces
void AddOverlayMakers() {
    using gpu::texturedumper::AddMaker;
    // the scope, one image per wide shape, each its own group (mouse.cpp switches on the nearest, ScopeGroup)
    AddMaker(0xceb1900a228b2a76ull, "@scope16x9/ceb1900a228b2a76_scope_16x9.png", Scope<16, 9>);
    AddMaker(0xceb1900a228b2a76ull, "@scope16x10/ceb1900a228b2a76_scope_16x10.png", Scope<16, 10>);
    AddMaker(0xceb1900a228b2a76ull, "@scope21x9/ceb1900a228b2a76_scope_21x9.png", Scope<64, 27>);
    AddMaker(0xceb1900a228b2a76ull, "@scope32x9/ceb1900a228b2a76_scope_32x9.png", Scope<32, 9>);
    // the P90's reflex sight (2026-12-11; user: stretched on wide frames): one full screen picture too, texture
    // 16942746d0aceac8 at clip -1..1 (F9 2d trace, only with the sight up). Its copy (256x512) is laid out as the
    // scope's: the housing's left half, the window's edge at its right edge, drawn mirrored for the right. So the same
    // squeeze, in the scope's groups, its sides clear (Reflex)
    AddMaker(0x16942746d0aceac8ull, "@scope16x9/16942746d0aceac8_reflex_16x9.png", Reflex<16, 9>);
    AddMaker(0x16942746d0aceac8ull, "@scope16x10/16942746d0aceac8_reflex_16x10.png", Reflex<16, 10>);
    AddMaker(0x16942746d0aceac8ull, "@scope21x9/16942746d0aceac8_reflex_21x9.png", Reflex<64, 27>);
    AddMaker(0x16942746d0aceac8ull, "@scope32x9/16942746d0aceac8_reflex_32x9.png", Reflex<32, 9>);
    // the other weapons' optics (2026-12-11; user F9 with each up: one full screen picture each at clip -1..1, absent
    // in a plain frame; the first three copied first: the scope's half layout): made as the reflex sight
    for (uint64_t key : {0xac93ae5287b9a8b2ull, 0x787177436bad0df5ull, 0x8a5bfb3d36ff4f9cull, 0x2b88139611015181ull,
                         0xd7af13ae563f1b68ull}) {
        static std::vector<std::string> files;  // AddMaker keeps the pointers
        char hex[17];
        std::snprintf(hex, sizeof hex, "%016llx", (unsigned long long)key);
        files.reserve(20);
        files.push_back(std::string("@scope16x9/") + hex + "_optic_16x9.png");
        AddMaker(key, files.back().c_str(), Reflex<16, 9>);
        files.push_back(std::string("@scope16x10/") + hex + "_optic_16x10.png");
        AddMaker(key, files.back().c_str(), Reflex<16, 10>);
        files.push_back(std::string("@scope21x9/") + hex + "_optic_21x9.png");
        AddMaker(key, files.back().c_str(), Reflex<64, 27>);
        files.push_back(std::string("@scope32x9/") + hex + "_optic_32x9.png");
        AddMaker(key, files.back().c_str(), Reflex<32, 9>);
    }
}

// the scope image group for the frame's shape (app::WideAspect), the nearest made; none at 4:3
const char* ScopeGroup(bool wide, float aspect) {
    if (!wide) return nullptr;
    const struct { float a; const char* g; } shapes[] = {
        {16.0f / 10, "scope16x10"}, {16.0f / 9, "scope16x9"}, {64.0f / 27, "scope21x9"}, {32.0f / 9, "scope32x9"}};
    const char* best = shapes[1].g;
    float d = 1e9f;
    for (const auto& s : shapes)
        if (std::fabs(s.a - aspect) < d) d = std::fabs(s.a - aspect), best = s.g;
    return best;
}
