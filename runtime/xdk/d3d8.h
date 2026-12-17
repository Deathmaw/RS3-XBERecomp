#pragma once
#include <mutex>
#include <vector>

#include "gpu/state.h"

namespace d3d {

gpu::State& State();
std::recursive_mutex& Lock();
// shows a D3DDevice_UpdateOverlay surface (YUY2 video) as a whole frame
void PresentOverlay(uint32_t surface);
// the title's Swaps so far: a game hook's frame number
uint32_t Presents();
// Ambient occlusion for a game hook: armed with the world camera's projection m (16 floats, row vectors) as it is
// set up, it goes over the bound scene and its depth before the frame's next depth clear once the world has drawn
// (games clear depth before the first person weapon), or at Occlusion, whichever comes first
void ArmOcclusion(const float* m, bool gtao);
// the viewport the title set last (x, y, w, h in its 640 x 480 pixels): a game hook places a camera's view by it
void CurrentViewport(uint32_t v[4]);
// the world drawn in a letterbox (full width, short, centred: a cutscene) in this frame or the last
bool Letterbox();
// a vertex shader constant as last set (hardware numbering: D3D register + 96)
void VertexConstant(uint32_t reg, float out[4]);
// the draws from now on fogged linearly by their view depth, start to end, in colour (ARGB), when their vertex program
// writes no fog (Ghost Recon 2's grass); off: the game's own fog again
void FogByDepth(bool on, float start = 0, float end = 0, uint32_t colour = 0);
// a render state as last set (D3DRENDERSTATETYPE as the SDK numbers it, gpu::kRs*)
uint32_t RenderState(uint32_t rs);
// F9: a label in the frame trace among the draws' letters (a game hook marks its own functions with it)
void TraceMark(const char* label);
// diagnostic: while set, each EndPush block is appended to out (its length in dwords, then the dwords); null stops
void CapturePushes(std::vector<uint32_t>* out);
void Occlusion();
// AO placed by a game's hooks: WorldBegin / WorldEnd around its view renderer (the draw pattern rules stand aside
// meanwhile), OcclusionBegin where its world is drawn and its effects start, OcclusionEnd after the effects
void WorldBegin();
void WorldEnd();
void OcclusionBegin();
void OcclusionEnd();
void TraceFrame();  // the next frame's draws and depth clears into the log (F9)
// a game hook told each screen space draw's box as it is drawn, in pixels of the game's frame (x0, y0, x1, y1); the
// title's thread
// with stage 0's texture (its guest D3DBaseTexture, 0 none) and size, and the span of texture coordinates used (when the
// vertex format gives them: an FVF with a TEX1 after the position and colours)
struct ScreenDraw {
    float x0, y0, x1, y1;
    uint32_t texture = 0, tex_width = 0, tex_height = 0;
    uint32_t fvf = 0, stride = 0;  // the vertex format (0: a vertex shader), stream 0's stride
    float raw[2][12] = {};  // the first two vertices' first 12 floats (for finding a vertex shader's texture coordinates)
    bool uv = false;
    float u0 = 0, v0 = 0, u1 = 0, v1 = 0;
};
using ScreenDrawFn = void (*)(const ScreenDraw&);
void OnScreenDraw(ScreenDrawFn fn);

}  // namespace d3d
