#pragma once
#include <cstdint>
#include <vector>

#include <dxgiformat.h>

#include "gpu/texture.h"

// Texture packs and texture dumps. A console texture is named by a hash of its level 0 bytes, size and format; an
// image in textures\replacement\ beside the exe with that hash in its name is drawn in its place at any resolution,
// and textures\dumps\ gets each texture once as a PNG or DDS file to edit or upscale.
namespace gpu::texturedumper {

// rows tightly packed, block rows for the BC formats
struct Level {
    std::vector<uint8_t> px;
    uint32_t pitch = 0;
};

// level 0 first
struct Image {
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0;
    uint32_t height = 0;
    std::vector<Level> levels;
};

enum class Lookup { None, Loading, Ready };

// latches the texture settings, the render thread's, and lists the pack again once its files changed.
// true then: every pack image loads anew, GPU copies made before are stale
bool Update();
// a group of the pack (its images under a folder named @name) on or off, from any thread: used while on, and the
// textures with an image in it made again at the next Update (as when a file of the pack changes)
void SetPackGroup(const char* name, bool on);
// a group whose images win over other groups' for the same texture while both are on (Rainbow Six 3's team panel
// frame, redrawn over the keyboard icons' copy of the same HUD texture), from any thread
void SetPackGroupOver(const char* name);
// changes with any texture setting: every texture's key and pack image are looked up again
uint32_t Generation();
// replacement on and the pack holds images
bool Replacing();

// the name of a texture's bytes, a P8 texture's with its 256 colours; 0 when neither the pack nor dumping applies
uint64_t Key(const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest, const uint32_t* palette);

// once per key while dumping: PNG level 0, or DDS with every level in the format the renderer uploads
void Dump(uint64_t key, const TextureDesc& d, const uint8_t* guest, const uint32_t* palette);

// Pack images a game makes from the player's own textures, which a release cannot carry (game data): the first time
// the texture with key is seen with replacement on, its level 0 is decoded to BGRA (rows packed), make turns it into
// the image (out, ow by oh, BGRA) and that is saved as file under textures\replacement\ unless a file is there
// already; the pack then loads it as any other. Any thread, before the texture is drawn. A texture can have several
// (each its own file); the same file again replaces its maker.
using MakeFn = bool (*)(const uint8_t* bgra, uint32_t w, uint32_t h, std::vector<uint8_t>& out, uint32_t& ow,
                        uint32_t& oh);
void AddMaker(uint64_t key, const char* file, MakeFn make);
// a game wrote images under textures\replacement\ itself (not by a maker): the pack is listed again at the next Update,
// from any thread
void PackWritten();
// Textures a game watches for (a screen of its own by a texture only it draws): Watch from any thread, then
// DrawnWithin(key, ms) is true when a texture with that key was drawn in the last ms milliseconds. Keys are worked
// out once something is watched.
void Watch(uint64_t key);
bool DrawnWithin(uint64_t key, uint32_t ms);
// the render thread, each texture bound to draw with (its key, 0 none)
void Drawn(uint64_t key);
// Where a watched texture is drawn: WatchBoxes(key) asks for it (any thread; a Watch too), then DrawnBoxes(key) gives
// the boxes of the last whole frame's draws with it on stage 0, the 2D canvas's clip space (x0, y0, x1, y1; y up;
// x -1..1 across the 4:3 canvas). Render thread: DrawBoxWanted (stage 0's key worth a box), AddDrawBox, EndFrameBoxes
struct DrawBox {
    float x0, y0, x1, y1;
};
void WatchBoxes(uint64_t key);
std::vector<DrawBox> DrawnBoxes(uint64_t key);
bool DrawBoxWanted(uint64_t key);
void AddDrawBox(uint64_t key, const DrawBox& box);
void EndFrameBoxes();
// the render thread, with each texture's key as it is latched
void Make(uint64_t key, const TextureDesc& d, const uint8_t* guest, const uint32_t* palette);

// Ready moves the image into out; the first ask starts loading it off the calling thread.
// None: replacement off, no pack image for key, or its file did not load
Lookup Take(uint64_t key, Image& out);

}  // namespace gpu::texturedumper
