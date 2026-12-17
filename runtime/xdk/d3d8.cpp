// Direct3D 8 (XDK 4831, 5659 and 5849) entry points the title calls, implemented on the host renderer.
// Resource creation, locking and the XG helpers stay recompiled: they only manage memory.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdlib>
#include <set>
#include <atomic>
#include <chrono>
#include <cmath>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "app/app.h"
#include "core/diag.h"
#include "gpu/backend.h"
#include "gpu/shaders.h"
#include "gpu/simple_dirty.h"
#include "gpu/texture.h"
#include "gpu/vertex.h"
#include "gpu/screen2d.h"
#include "xdk/d3d8.h"
#include "xdk/hle.h"
#include "xdk/layout.h"

using namespace kernel;

namespace dispatch {
bool InCode(uint32_t va);  // cpu/dispatch.cpp
}

// configs written before the SDK knew the name
#ifndef SYM_D3DDevice_BeginPush
#define SYM_D3DDevice_BeginPush FFFFFE00
#define HAS_D3DDevice_BeginPush 0
#endif
#ifndef SYM_D3DDevice_EndPush
#define SYM_D3DDevice_EndPush FFFFFE01
#define HAS_D3DDevice_EndPush 0
#endif
#ifndef SYM_D3DDevice_GetVertexShader
#define SYM_D3DDevice_GetVertexShader FFFFFE40
#define HAS_D3DDevice_GetVertexShader 0
#endif
#ifndef SYM_D3DDevice_GetPixelShader
#define SYM_D3DDevice_GetPixelShader FFFFFE41
#define HAS_D3DDevice_GetPixelShader 0
#endif
#ifndef SYM_D3DDevice_SetVertexShaderInput
#define SYM_D3DDevice_SetVertexShaderInput FFFFFE42
#define HAS_D3DDevice_SetVertexShaderInput 0
#endif
#ifndef HAS_D3D_FvfShader
#define SYM_D3D_FvfShader 0
#define HAS_D3D_FvfShader 0
#endif
#ifndef HAS_D3D_InternalAddRef
#define SYM_D3D_InternalAddRef 0
#define HAS_D3D_InternalAddRef 0
#endif
#ifndef HAS_D3D_InternalRelease
#define SYM_D3D_InternalRelease 0
#define HAS_D3D_InternalRelease 0
#endif
#ifndef HAS_D3D_InitDefaultState
#define SYM_D3D_InitDefaultState 0
#define HAS_D3D_InitDefaultState 0
#endif
#ifndef SYM_D3DDevice_SetPalette
#define SYM_D3DDevice_SetPalette FFFFFE02
#define HAS_D3DDevice_SetPalette 0
#endif
#ifndef SYM_D3DDevice_GetVertexShaderFunction
#define SYM_D3DDevice_GetVertexShaderFunction FFFFFE03
#define HAS_D3DDevice_GetVertexShaderFunction 0
#endif
#ifndef SYM_D3DDevice_GetTile
#define SYM_D3DDevice_GetTile FFFFFE04
#define HAS_D3DDevice_GetTile 0
#endif
#ifndef SYM_D3DDevice_SetRenderTargetFast
#define SYM_D3DDevice_SetRenderTargetFast FFFFFE05
#define HAS_D3DDevice_SetRenderTargetFast 0
#endif
#ifndef SYM_D3DDevice_LoadVertexShaderProgram
#define SYM_D3DDevice_LoadVertexShaderProgram FFFFFE06
#define HAS_D3DDevice_LoadVertexShaderProgram 0
#endif
#ifndef SYM_D3DDevice_GetRasterStatus
#define SYM_D3DDevice_GetRasterStatus FFFFFE07
#define HAS_D3DDevice_GetRasterStatus 0
#endif
#ifndef SYM_D3DDevice_Reset
#define SYM_D3DDevice_Reset FFFFFE08
#define HAS_D3DDevice_Reset 0
#endif
#ifndef SYM_D3DDevice_RunPushBuffer
#define SYM_D3DDevice_RunPushBuffer FFFFFE09
#define HAS_D3DDevice_RunPushBuffer 0
#endif
#ifndef SYM_D3D_BlockOnNonSurfaceResource
#define SYM_D3D_BlockOnNonSurfaceResource FFFFFE0A
#define HAS_D3D_BlockOnNonSurfaceResource 0
#endif
#ifndef SYM_D3DDevice_SetBackBufferScale
#define SYM_D3DDevice_SetBackBufferScale FFFFFE0B
#define HAS_D3DDevice_SetBackBufferScale 0
#endif
#ifndef SYM_D3DDevice_DrawIndexedVerticesUP
#define SYM_D3DDevice_DrawIndexedVerticesUP FFFFFE0C
#define HAS_D3DDevice_DrawIndexedVerticesUP 0
#endif

namespace d3d {

namespace {

// D3D globals of this build
constexpr hle::Va kDevice = SYM(D3D_Device);        // the static CDevice, g_pDevice points at it
constexpr hle::Va kDevicePtr = SYM(D3D_pDevice);
constexpr hle::Va kIndexData = SYM(D3D_IndexData);  // index data base the inline draws read
constexpr hle::Va kDirtyFlags = SYM(D3D_DirtyFlags);
constexpr hle::Va kTextureState = SYM(D3D_DeferredTextureState);  // [4][32]
constexpr hle::Va kRenderState = SYM(D3D_RenderState);            // [166]
constexpr hle::Va kStreams = SYM(D3D_Streams);                    // [16] stride, offset, buffer
constexpr hle::Va kSimpleEncode = SYM(D3D_SimpleRenderStateEncode);

// CDevice fields mirrored so the recompiled getters and resource code see what the XDK would
constexpr uint32_t kDevPush = XDK_CDevice_Push, kDevThreshold = XDK_CDevice_PushThreshold,
                   kDevBaseVertex = XDK_CDevice_BaseVertex, kDevIndexBuffer = XDK_CDevice_IndexBuffer,
                   kDevTextures = XDK_CDevice_Textures, kDevRenderTarget = XDK_CDevice_RenderTarget,
                   kDevDepth = XDK_CDevice_Depth, kDevSwapCount = XDK_CDevice_SwapCount,
                   kDevBackBuffer = XDK_CDevice_BackBuffer, kDevFrontBuffer = XDK_CDevice_FrontBuffer,
                   kDevZScale = XDK_CDevice_ZScale, kDevSuperX = XDK_CDevice_SuperSampleX,
                   kDevSuperY = XDK_CDevice_SuperSampleY, kDevTransforms = XDK_CDevice_Transforms,
                   kDevPalettes = XDK_CDevice_Palettes;
constexpr uint32_t kStageStates = XDK_TextureState_Stage, kStreamSize = XDK_Stream_Size;

gpu::State g_state;
std::unique_ptr<gpu::Backend> g_backend;
std::recursive_mutex g_lock;

// every write to g_state.simple goes through here or marks it
void SetSimple(uint32_t method, uint32_t v) {
    g_state.simple[method >> 2] = v;
    gpu::MarkSimple(method >> 2);
}

std::unordered_map<uint32_t, std::shared_ptr<gpu::VertexShader>> g_vs;
std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> g_ps;
std::array<uint32_t, 3> g_buffers{};  // front, back surfaces
uint32_t g_buffer_count = 2;
bool g_swap_copy = false;  // D3DPRESENT_PARAMETERS SwapEffect COPY or COPY_VSYNC: Swap keeps the back buffer
uint32_t g_depth = 0;
// the console's frame buffers are the multisample factor times the asked size, and after SetBackBufferScale it draws
// to only their top-left part; CopyRects blits those pixels as they lie
uint32_t g_ms_x = 1, g_ms_y = 1;
float g_bb_x = 1, g_bb_y = 1;
uint32_t g_scratch_push = 0, g_scratch_size = 0;
uint32_t g_walk = 0;  // first scratch command not read yet

uint32_t Dev(uint32_t off) { return R32(kDevice + off); }
void SetDev(uint32_t off, uint32_t v) { W32(kDevice + off, v); }

// The device's own references: a count in bits 19 to 22 of the resource's first dword. A surface's first one
// also holds its parent. The library's functions do it when the image has them, inlined ones are done here.
void AddRef(X86Context& ctx, uint32_t res) {
    if (!res) return;
    if (HAS(D3D_InternalAddRef)) {
        GUEST_CALL(D3D_InternalAddRef, ctx, {res});
        return;
    }
    uint32_t common = R32(res);
    if (!(common & 0x780000) && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) W32(parent, R32(parent) + 0x80000);
    W32(res, R32(res) + 0x80000);
}
void Release(X86Context& ctx, uint32_t res) {
    if (!res) return;
    if (HAS(D3D_InternalRelease)) {
        GUEST_CALL(D3D_InternalRelease, ctx, {res});
        return;
    }
    // the library frees a resource nothing holds any more; without its function the memory stays
    auto drop = [](uint32_t r) {
        W32(r, R32(r) - 0x80000);
        if (!(R32(r) & 0x78FFFF)) LOG_FIRST(8, "d3d: resource %08X is not freed, the image has no D3D_InternalRelease", r);
    };
    uint32_t common = R32(res);
    if ((common & 0x780000) == 0x80000 && (common & 0x70000) == 0x50000)
        if (uint32_t parent = R32(res + 0x14)) drop(parent);
    drop(res);
}

void Walk(uint32_t end);

// Hardware commands a caller still pushes go to a scratch buffer, rewound at every request once Walk has read it
uint32_t ScratchPush(uint32_t bytes = 0) {
    Walk(Dev(kDevPush));
    uint32_t need = std::max<uint32_t>(0x10000, (bytes + 0x1FFF) & ~0xFFFu);
    if (need > g_scratch_size) {
        if (g_scratch_push) mem::FreeContiguous(g_scratch_push);
        g_scratch_push = mem::AllocContiguous(need, 0, 0xFFFFFFFF, 0x1000);
        g_scratch_size = need;
    }
    SetDev(kDevPush, g_scratch_push);
    SetDev(kDevThreshold, g_scratch_push + g_scratch_size - 0x1000);
    g_walk = g_scratch_push;
    return g_scratch_push;
}

gpu::Surface SurfaceOf(uint32_t header) {
    gpu::Surface s;
    s.header = header;
    if (header) {
        s.data = R32(header + 4);
        s.format = R32(header + 12);
        s.size = R32(header + 16);
    }
    return s;
}

uint32_t NewSurface(uint32_t w, uint32_t h, uint32_t fmt, uint32_t bpp) {
    uint32_t pitch = (w * bpp + 63) & ~63u;
    uint32_t data = mem::AllocContiguous(pitch * h, 0, 0xFFFFFFFF, 0x1000);
    uint32_t hdr = mem::AllocSystem(24);
    W32(hdr + 0, 0x000D0001);  // surface, one reference, one internal reference held by the device
    W32(hdr + 4, mem::PhysicalFromVirtual(data));
    W32(hdr + 8, 0);
    W32(hdr + 12, 0x00010021 | (fmt << 8));  // dma A, 2D, one level
    W32(hdr + 16, (w - 1) | (h - 1) << 12 | (pitch / 64 - 1) << 24);
    W32(hdr + 20, 0);
    return hdr;
}

void SyncDeferred() {
    // deferred states live in the title's memory, the inline SetRenderState and SetTextureStageState write them
    for (uint32_t i = gpu::kRsDeferredFirst; i < gpu::kRsComplexFirst; i++) g_state.rs[i] = R32(kRenderState + i * 4);
    for (int s = 0; s < 4; s++)
        for (uint32_t i = 0; i < gpu::kTssBumpEnvMat00; i++) g_state.tss[s][i] = R32(kTextureState + (s * kStageStates + i) * 4);
}

float ZScale(const gpu::Surface& zs) {
    uint32_t f = zs.header ? (zs.format >> 8) & 0xFF : 0x2E;
    return f == 0x2C || f == 0x30 ? 65535.0f : 16777215.0f;
}

bool g_own_constants = false;  // D3DSCM_NORESERVEDCONSTANTS: c-38 and c-37 are the title's

// c-38 and c-37 hold the viewport scale and offset, as D3D_GetViewportOffsetAndScale computes them
void UpdateViewportConstants() {
    auto& v = g_state.viewport;
    g_state.zscale = ZScale(g_state.zs);
    float hw = v.w * 0.5f, hh = v.h * 0.5f;
    if (!g_own_constants) {
        g_state.vsc[58] = {hw, -hh, (v.max_z - v.min_z) * g_state.zscale, 0};
        g_state.vsc[59] = {v.x + g_state.ss_offset_x + hw, v.y + g_state.ss_offset_y + hh, v.min_z * g_state.zscale, 0};
    }
    // the viewport as the library's SetViewport stores it, for inlined readers
    if (XDK_CDevice_Viewport != xdk::kUnknown) {
        uint32_t p = kDevice + XDK_CDevice_Viewport;
        W32(p, v.x);
        W32(p + 4, v.y);
        W32(p + 8, v.w);
        W32(p + 12, v.h);
        std::memcpy(HostPtr(p + 16), &v.min_z, 4);
        std::memcpy(HostPtr(p + 20), &v.max_z, 4);
    }
}

void SetComplex(uint32_t rs, uint32_t v) {
    g_state.rs[rs] = v;
    W32(kRenderState + rs * 4, v);
}

// The library's default render and texture stage states; its pushes land in the scratch buffer
void ApplyDefaultStates(X86Context& ctx) {
    if (HAS(D3D_InitDefaultState)) GUEST_CALL(D3D_InitDefaultState, ctx, {});
    else LOG_FIRST(1, "d3d: the image has no D3D_InitDefaultState, default states were not applied");
}

// The frame buffers a D3DPRESENT_PARAMETERS asks for become the device's targets, the viewport covers them. The
// renderer is made at the first ones' size.
void SetFrameBuffers(const char* caller, uint32_t pp) {
    uint32_t w = R32(pp), h = R32(pp + 4), fmt = R32(pp + 8), count = std::max<uint32_t>(R32(pp + 12), 1);
    uint32_t auto_depth = R32(pp + 0x20), depth_fmt = R32(pp + 0x24), interval = R32(pp + 0x30);
    if (!w) w = 640;
    if (!h) h = 480;
    uint32_t ms = R32(pp + 0x10);  // D3DMULTISAMPLE_TYPE: samples across in bits 4-7, down in bits 0-3
    g_ms_x = std::max<uint32_t>(ms >> 4 & 0xF, 1);
    g_ms_y = std::max<uint32_t>(ms & 0xF, 1);
    LOGI("d3d: %s %ux%u format %X buffers %u swap effect %u depth %u format %X interval %X flags %X", caller, w, h,
         fmt, count, R32(pp + 0x14), auto_depth, depth_fmt, interval, R32(pp + 0x28));
    g_swap_copy = R32(pp + 0x14) == 3 || R32(pp + 0x14) == 4;  // D3DSWAPEFFECT_COPY, D3DSWAPEFFECT_COPY_VSYNC
    uint32_t color_fmt = gpu::LinearColorFormat(fmt);
    uint32_t zf = auto_depth ? gpu::LinearDepthFormat(depth_fmt) : 0;
    // surfaces of the same shape are kept: a title wraps their memory in textures of its own across a Reset
    static std::array<uint32_t, 5> made{};
    std::array<uint32_t, 5> asked{w, h, color_fmt, std::min<uint32_t>(count + 1, 3), zf};
    if (asked != made) {
        made = asked;
        g_buffer_count = asked[3];
        for (uint32_t i = 0; i < g_buffer_count; i++) g_buffers[i] = NewSurface(w, h, color_fmt, 4);
        g_depth = zf ? NewSurface(w, h, zf, zf == 0x30 || zf == 0x31 ? 2 : 4) : 0;  // 0x30 LIN_D16, 0x31 LIN_F16
    }
    if (!g_backend) {
        g_backend = gpu::CreateBackend();
        if (!g_backend->Init(w, h)) {
            LOGE("d3d: renderer init failed");
            // no owner window: this runs on the title's thread and the window may already be fullscreen over the box
            MessageBoxW(nullptr,
                        L"Direct3D 12 could not be started. Make sure your graphics card supports it and its driver "
                        L"is up to date.",
                        app::kGame.short_title, MB_ICONERROR | MB_TOPMOST);
            kernel::Shutdown(1);
        }
        // XBE_SYNC_RENDER: drawn on the title's thread, each draw reading its memory at the call (diagnostics: is a
        // fault memory the title reuses before the render thread gets there; Rainbow Six 3's credits, 2026-12-08)
        if (std::getenv("XBE_SYNC_RENDER")) {
            LOGR("d3d: XBE_SYNC_RENDER, no render thread");
        } else {
            g_backend = gpu::CreateThreadedBackend(std::move(g_backend));
        }
    }
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    SetDev(kDevRenderTarget, g_buffers[1]);
    SetDev(kDevDepth, g_depth);
    SetDev(kDevBackBuffer, g_buffers[1]);
    SetDev(kDevFrontBuffer, g_buffers[1]);
    float one = 1.0f, zs = g_depth && (R32(g_depth + 12) >> 8 & 0xFF) == 0x30 ? 65535.0f : 16777215.0f;
    std::memcpy(HostPtr(kDevice + kDevSuperX), &one, 4);
    std::memcpy(HostPtr(kDevice + kDevSuperY), &one, 4);
    std::memcpy(HostPtr(kDevice + kDevZScale), &zs, 4);
    // fields the library's init sets that inlined library code and the default states read
    if (XDK_CDevice_AutoDepth != xdk::kUnknown) SetDev(XDK_CDevice_AutoDepth, g_depth);
    if (XDK_CDevice_BackBufferScale != xdk::kUnknown) {
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale), &one, 4);
        std::memcpy(HostPtr(kDevice + XDK_CDevice_BackBufferScale + 4), &one, 4);
    }
    g_state.rt = SurfaceOf(g_buffers[1]);
    g_state.zs = SurfaceOf(g_depth);
    UpdateViewportConstants();
}

constexpr bool kVBlank = XDK_CDevice_VBlankCount != xdk::kUnknown && XDK_CDevice_VBlankEvent != xdk::kUnknown &&
                         XDK_CDevice_VBlankCallback != xdk::kUnknown;

// what the library's vertical blank interrupt leaves for the title: count, event, callback
void VerticalBlank(X86Context& ctx) {
    using clock = std::chrono::steady_clock;
    uint32_t info = mem::AllocSystem(12), shown = 0;
    auto next = clock::now();
    for (;;) {
        next = std::max(next + std::chrono::microseconds(16667), clock::now());
        std::this_thread::sleep_until(next);
        uint32_t count = Dev(XDK_CDevice_VBlankCount) + 1, swaps = Dev(kDevSwapCount);
        SetDev(XDK_CDevice_VBlankCount, count);
        ObjectRef event = FromPointer(kDevice + XDK_CDevice_VBlankEvent);
        SetEvent(*event);
        if (uint32_t callback = Dev(XDK_CDevice_VBlankCallback)) {
            // blank count, swaps shown, 1 when this blank showed one
            W32(info, count);
            W32(info + 4, swaps);
            W32(info + 8, swaps != shown);
            CallGuest(ctx, callback, {info});
        }
        shown = swaps;
        // the title clears the event in its own memory before a wait, which the host object does not see
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        ResetEvent(*event);
    }
}

}  // namespace

gpu::State& State() { return g_state; }
std::recursive_mutex& Lock() { return g_lock; }

}  // namespace d3d

using namespace d3d;

// device

HLE_STDCALL(Direct3D_CreateDevice, 6) {
    XDK_REQUIRE("d3d", XDK_DATA(D3D_Device), XDK_DATA(D3D_pDevice), XDK_DATA(D3D_DirtyFlags),
                XDK_DATA(D3D_DeferredTextureState), XDK_DATA(D3D_RenderState), XDK_DATA(D3D_Streams),
                XDK_DATA(D3D_SimpleRenderStateEncode));
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Push), XDK_KEY(CDevice_PushThreshold), XDK_KEY(CDevice_BaseVertex),
                XDK_KEY(CDevice_IndexBuffer), XDK_KEY(CDevice_ZScale), XDK_KEY(CDevice_SuperSampleX),
                XDK_KEY(CDevice_SuperSampleY), XDK_KEY(CDevice_Transforms), XDK_KEY(CDevice_Textures),
                XDK_KEY(CDevice_RenderTarget), XDK_KEY(CDevice_Depth), XDK_KEY(CDevice_BackBuffer),
                XDK_KEY(CDevice_FrontBuffer), XDK_KEY(CDevice_SwapCount), XDK_KEY(CDevice_Size),
                XDK_KEY(DirtyFlags_Texture), XDK_KEY(TextureState_Stage), XDK_KEY(Stream_Size),
                XDK_KEY(Stream_Stride), XDK_KEY(Stream_Buffer));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    std::memset(HostPtr(kDevice), 0, XDK_CDevice_Size);
    W32(kDevicePtr, kDevice);
    ScratchPush();
    g_state = gpu::State{};
    gpu::MarkAllSimple();
    gpu::g_simple_tracked = true;
    SetFrameBuffers("CreateDevice", a[4]);
    // 60 Hz, widescreen
    if (XDK_CDevice_DisplayFlags != xdk::kUnknown) SetDev(XDK_CDevice_DisplayFlags, 0x400000 | (app::Widescreen() ? 0x10000 : 0));
    // the miniport's hardware init leaves an identity ramp in slot 0, which GetGammaRamp reads until one is set
    if (XDK_CDevice_GammaRamps != xdk::kUnknown) {
        uint8_t* ramp = static_cast<uint8_t*>(HostPtr(kDevice + XDK_CDevice_GammaRamps));  // red, green, blue
        for (uint32_t i = 0; i < 256; i++) ramp[i] = ramp[256 + i] = ramp[512 + i] = uint8_t(i);
    }
    if (HAS(D3D_FvfShader) && XDK_CDevice_VertexShader != xdk::kUnknown) SetDev(XDK_CDevice_VertexShader, SYM(D3D_FvfShader));
    if (kVBlank) {
        // notification event, signalled
        SetDev(XDK_CDevice_VBlankEvent, 0x00040000);
        SetDev(XDK_CDevice_VBlankEvent + 4, 1);
        static bool started = false;
        if (!started) StartHostThread("vertical blank", VerticalBlank);
        started = true;
    }
    ApplyDefaultStates(ctx);
    if (a[5]) W32(a[5], kDevice);
    return 0;
}

HLE_STDCALL(D3DDevice_Release, 0) { return 1; }

// synchronisation, the renderer never runs behind

HLE_STDCALL(D3D_BlockOnResource, 1) {
    uint32_t res = a[0];
    if (res && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        uint32_t type = R32(res) & 0x70000;  // 0x40000 texture, 0x50000 surface
        if (type == 0x40000 || type == 0x50000) {
            uint32_t data = mem::VirtualFromPhysical(R32(res + 4));
            // perf diagnostic: who blocks on which surface, once each
            static std::unordered_set<uint32_t> seen;
            if (diag::Perf() && seen.insert(data).second) {
                uint32_t code[4] = {}, n = 0;
                for (uint32_t i = 0; i < 32 && n < 4; i++) {
                    uint32_t v = R32(ctx.esp + i * 4);
                    if (dispatch::InCode(v)) code[n++] = v;
                }
                LOGI("d3d: BlockOnResource on surface %08X, stack %08X %08X %08X %08X", data, code[0], code[1], code[2], code[3]);
            }
            g_backend->Sync(data, 0);
        } else {
            g_backend->WaitResource(res);
        }
    }
    gpu::MarkDirty(res);
    return 0;
}
// lock(resource, face, level, locked, rect, flags): D3DLOCK_NOOVERWRITE skips the block above, yet a
// title may read what the GPU drew
HLE_WRAP(Lock2DSurface, 6) {
    uint32_t res = a[0];
    if ((a[5] & 0x20) && res && g_backend) {  // D3DLOCK_NOOVERWRITE
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->SyncLate(mem::VirtualFromPhysical(R32(res + 4)));
    }
}
HLE_STDCALL(D3DResource_BlockUntilNotBusy, 1) {
    if (a[0] && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    gpu::MarkDirty(a[0]);
    return 0;
}
// (resource): Lock2 of a vertex buffer or palette. The library waits on GPU time stamps, which the host does not keep
// (BlockOnTime returns at once), so a title refilling a buffer would overwrite draws not yet taken.
HLE_STDCALL(D3D_BlockOnNonSurfaceResource, 1) {
    if (a[0] && g_backend) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_backend->WaitResource(a[0]);
    }
    gpu::MarkDirty(a[0]);
    return 0;
}
HLE_STDCALL(D3DResource_IsBusy, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t res = a[0];
    if (!res) return 0;
    // set on the device, a surface also through its texture
    uint32_t common = R32(res), parent = (common & 0x70000) == 0x50000 ? R32(res + 0x14) : 0;
    if ((common & 0x780000) || (parent && (R32(parent) & 0x780000))) return 1;  // internal reference count
    return g_backend && g_backend->Busy(res) ? 1 : 0;
}
HLE_STDCALL(D3D_BlockOnTime, 2) { return 0; }
HLE_STDCALL(D3DDevice_BlockOnFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->WaitFence(a[0]);
    return 0;
}
HLE_STDCALL(D3DDevice_InsertFence, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3DDevice_IsFencePending, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend && g_backend->FencePending(a[0]) ? 1 : 0;
}
HLE_STDCALL(D3D_SetFence, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return g_backend ? g_backend->Fence() : 0;
}
HLE_STDCALL(D3D_KickOffAndWaitForIdle, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->Flush();
    return 0;
}
HLE_FASTCALL(CDevice_KickOff, 0) { return 0; }

HLE_STDCALL(D3DDevice_MakeSpace, 0) {
    LOG_FIRST(16, "d3d: MakeSpace from %08X, some caller still pushes hardware commands", R32(ctx.esp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return ScratchPush();
}
HLE_STDCALL(D3D_MakeRequestedSpace, 2) {
    LOG_FIRST(16, "d3d: MakeRequestedSpace from %08X", R32(ctx.esp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return ScratchPush();
}

HLE_STDCALL(D3DDevice_BlockUntilVerticalBlank, 0) {
    std::this_thread::sleep_for(std::chrono::milliseconds(16));
    return 0;
}
// (status): D3DRASTER_STATUS {InVBlank, ScanLine} on a 60 Hz frame clock. The library reads the GPU's scanline,
// which counts the front buffer's lines, then the blank: 45 lines per 480 shown, as on NTSC.
HLE_STDCALL(D3DDevice_GetRasterStatus, 1) {
    constexpr int64_t kFrameMicroseconds = 16667;
    constexpr uint32_t kBlankLines = 45;
    constexpr uint32_t kShownLines = 480;
    uint32_t shown = g_buffers[0] ? (R32(g_buffers[0] + 0x10) >> 12 & 0xFFF) + 1 : kShownLines;
    uint32_t lines = shown + shown * kBlankLines / kShownLines;
    auto now = std::chrono::steady_clock::now().time_since_epoch();
    int64_t into_frame = std::chrono::duration_cast<std::chrono::microseconds>(now).count() % kFrameMicroseconds;
    uint32_t line = uint32_t(into_frame * lines / kFrameMicroseconds);
    W32(a[0], line >= shown);
    W32(a[0] + 4, line < shown ? line : 0);
    return 0;
}
HLE_STDCALL(D3DDevice_SetFlickerFilter, 1) { return 0; }
HLE_STDCALL(D3DDevice_SetSoftDisplayFilter, 1) { return 0; }
// (x, y): the console draws to a scaled-down part of the back buffer and enlarges it on display; the host draws
// every frame at its own render scale, and only a copy out of the back buffer places it as the console would
HLE_STDCALL(D3DDevice_SetBackBufferScale, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_bb_x = ArgF(a, 0);
    g_bb_y = ArgF(a, 1);
    return 0;
}
// the front buffer, read back at the guest size, is kept for the next instance after a quick reboot, which may
// fade from it at its first frames
HLE_STDCALL(D3DDevice_PersistDisplay, 0) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t front = g_buffers[0], size = R32(front + 0x10);
    uint32_t pitch = ((size >> 24 & 0xFF) + 1) * 64, height = (size >> 12 & 0xFFF) + 1, bytes = pitch * height;
    uint32_t data = mem::VirtualFromPhysical(R32(front + 4));
    if (g_backend) g_backend->Sync(data, bytes);
    kernel::SavePersistedDisplay(R32(front), R32(front + 0xC), size, HostPtr(data), bytes);
    LOGI("d3d: PersistDisplay, %u bytes", bytes);
    return 0;
}
HLE_STDCALL(D3DDevice_FlushVertexCache, 0) { return 0; }

// The library keeps the ramp in one of two device slots for GetGammaRamp: both get it, whichever one its index names
HLE_STDCALL(D3DDevice_SetGammaRamp, 2) {
    uint8_t ramp[768];
    std::memcpy(ramp, HostPtr(a[1]), 768);
    if (XDK_CDevice_GammaRamps != xdk::kUnknown)
        for (uint32_t slot = 0; slot < 2; slot++)
            std::memcpy(HostPtr(kDevice + XDK_CDevice_GammaRamps + slot * sizeof(ramp)), ramp, sizeof(ramp));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_backend) g_backend->SetGamma(ramp);
    return 0;
}

// targets and presentation

namespace {
// the device's targets become rt and zs, the references move from the old ones
void ApplyRenderTarget(X86Context& ctx, uint32_t rt, uint32_t zs) {
    AddRef(ctx, rt);
    uint32_t old_rt = Dev(kDevRenderTarget);
    uint32_t old_zs = Dev(kDevDepth);
    SetDev(kDevRenderTarget, rt);
    SetDev(kDevDepth, zs);
    AddRef(ctx, zs);
    Release(ctx, old_rt);
    Release(ctx, old_zs);
    g_state.rt = SurfaceOf(rt);
    g_state.zs = SurfaceOf(zs);
}
}  // namespace

namespace {
void ReleaseParticles();  // below: the particles held from the occlusion drawn
void LeaveTarget(uint32_t zs);  // below: before a render target change to that depth buffer
void NoteTargetChange();  // below: F9 marks each render target change
}  // namespace

HLE_STDCALL(D3DDevice_SetRenderTarget, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t rt = a[0] ? a[0] : Dev(kDevRenderTarget);
    LeaveTarget(a[1]);  // held particles belong to the target they were drawn for
    ApplyRenderTarget(ctx, rt, a[1]);
    NoteTargetChange();
    // SetRenderTarget resets the viewport to the whole target
    uint32_t w, h;
    gpu::SurfaceSize(g_state.rt, w, h);
    g_state.viewport = {0, 0, w, h, 0.0f, 1.0f};
    UpdateViewportConstants();
    return 0;
}

// (rt, zs, flags): the surfaces alone, the viewport stays as it was
HLE_STDCALL(D3DDevice_SetRenderTargetFast, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    LeaveTarget(a[1]);
    ApplyRenderTarget(ctx, a[0], a[1]);
    NoteTargetChange();
    return 0;
}

HLE_STDCALL(D3DDevice_GetBackBuffer2, 1) {
    int32_t i = int32_t(a[0]);
    uint32_t s = i < 0 ? g_buffers[0] : g_buffers[std::min<uint32_t>(uint32_t(i) + 1, g_buffer_count - 1)];
    W32(s, R32(s) + 1);
    return s;
}

HLE_STDCALL(D3DDevice_GetRenderTarget2, 0) {
    uint32_t s = Dev(kDevRenderTarget);
    if (s) W32(s, R32(s) + 1);
    return s;
}

HLE_STDCALL(D3DDevice_GetDepthStencilSurface2, 0) {
    uint32_t s = Dev(kDevDepth);
    if (s) W32(s, R32(s) + 1);
    return s;
}

namespace {
std::atomic<uint32_t> g_presents{0};

// Ambient occlusion: armed when the world's camera is set up, it goes in before the frame's next depth clear once
// the world has drawn (a game clears depth before its first person weapon), or when the game says so
// (d3d::Occlusion), whichever comes first; once a frame
uint64_t g_draws = 0;  // draws sent, all kinds
struct ArmedOcclusion {
    bool armed = false;
    uint32_t frame = 0;  // g_presents when armed
    uint64_t draws = 0;  // g_draws when armed
    float p[gpu::kOcclusionParams] = {};
};
ArmedOcclusion g_ao;
uint32_t g_ao_clears = 0;             // depth clears since arming
constexpr uint64_t kWorldDraws = 48;  // draws since arming that make a world, not a sky pass ahead of it
constexpr uint64_t kMinWorld = 8;     // the fewest, once blended draws show the world is done (BeforeDraw)
bool g_ao_blended = false;            // a blended draw not writing depth since arming
// the world's own targets and viewport: those of the last draw writing depth since arming. The occlusion goes over
// them whatever is bound when it runs: Ghost Recon 2 ends its world with a depth clear while a 256x256 colour table
// is its target, no depth bound, and AO went there and was dropped (AO never showed; user, 2026-11-21)
bool g_ao_scene = false;
gpu::Surface g_ao_rt, g_ao_zs;
gpu::Viewport g_ao_vp;
// the frame buffers presented so far (data, without the cached bit): only a draw into one of them is the world (Ghost
// Recon 2 writes depth into its water picture too)
std::unordered_set<uint32_t> g_ao_frames;
uint32_t g_letterbox_at = 0;  // g_presents + 1 when the world was last drawn in a letterbox

// Particles held back. Smoke and dust (DrawVerticesUP, blended, not writing depth, not additive) must not have AO
// under them, but every solid and alpha tested draw must have it, and the order varies by map: smoke before the last
// depth writing draws (a corridor cutscene), a muzzle smoke puff before the desert's bushes. Picking the moment from
// the order failed on each in turn (2026-11-13). So while the world is drawn they are kept, with their state and
// vertices, and drawn after the occlusion (or before anything that must come after them: a depth clear, a screen
// space draw, another target, the frame's end), in their order. Additive ones (flashes, sparks) go at once: AO under
// added light does not show.
struct HeldDraw {
    gpu::State state;
    uint32_t prim = 0, count = 0, stride = 0;
    std::vector<uint8_t> vertices;
    std::vector<uint16_t> indices;
    uint32_t tex[4][5] = {};  // the stages' texture headers when held
};
std::vector<std::unique_ptr<HeldDraw>> g_held;  // kept between frames, the first g_held_n in use
size_t g_held_n = 0;
uint32_t UpVertices(const void* src, uint32_t bytes);  // below

// F9: one frame's draws and depth clears into the log, as runs (letters at BeforeDraw),
// Z a depth clear, A ambient occlusion, C the world camera armed
std::atomic<bool> g_trace_asked{false};
bool g_tracing = false;
int g_trace_lines = 0;  // "draw trace" lines this trace
std::string g_trace;
struct TraceFog {
    uint32_t draws = 0;
    char letter = 0;
    uint64_t hash = 0;
};
std::map<std::pair<float, float>, TraceFog> g_trace_fog;  // F9: draws by their programs' fog range (BeforeDraw)
char g_trace_last = 0;
uint32_t g_trace_run = 0;

void TraceFlush() {
    if (!g_trace_run) return;
    g_trace += g_trace_last;
    if (g_trace_run > 1) g_trace += std::to_string(g_trace_run);
    g_trace += ' ';
    g_trace_run = 0;
}

// F9: the game's call stack at the first draw of each kind (letter) in the traced frame, to find which of its
// functions draws what (the draw functions below set the game's context for it)
X86Context* g_draw_ctx = nullptr;
struct DrawCtx {
    explicit DrawCtx(X86Context& c) { g_draw_ctx = &c; }
    ~DrawCtx() { g_draw_ctx = nullptr; }
};
std::string g_stack_seen;
}  // namespace

// F9: a label in the frame trace among the draws' letters (a game hook marks its functions with it)
void TraceMarkImpl(const char* label) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (!g_tracing) return;
    TraceFlush();
    g_trace += "[";
    g_trace += label;
    g_trace += "] ";
}

namespace {

void Trace(char c) {
    if (!g_tracing) return;
    if (c != g_trace_last && g_draw_ctx && g_stack_seen.find(c) == std::string::npos) {
        g_stack_seen += c;
        LOGR("draw trace: game stack at the first '%c' (draw %llu)", c, (unsigned long long)g_draws);
        kernel::LogGuestStack(*g_draw_ctx, 96);
    }
    if (c != g_trace_last) TraceFlush();
    g_trace_last = c;
    g_trace_run++;
}
// F9: a render target change, '>' in the trace, and the target in the log
void NoteTargetChange() {
    if (!g_tracing) return;
    Trace('>');
    uint32_t w = 0, h = 0;
    gpu::SurfaceSize(g_state.rt, w, h);
    LOGR("draw trace: render target %08X %ux%u, depth %08X", g_state.rt.data, w, h, g_state.zs.data);
}

void RunOcclusion();
void FinishOcclusion();  // below: lays a worked out occlusion over the scene (GameInfo::ao_smoke_mask)
// an occlusion worked out and not yet laid over the scene (ao_smoke_mask): particles are held on until it is
bool g_ao_pending = false;
// a game hook marks its view renderer (d3d::WorldBegin .. WorldEnd) and the effects after its world (OcclusionBegin ..
// OcclusionEnd): AO goes there, and the draw pattern rules (BeforeDraw, LeaveTarget, Clear) stand aside meanwhile
bool g_world_hooked = false;
// ... and inside it the effects (OcclusionBegin .. OcclusionEnd): only those are held and go into the smoke mask. The
// world's own blended draws stay where the game puts them: Ghost Recon 2's sky haze (no depth test, drawn before the
// trees) was held as smoke and laid over the trees and the player as a white haze, and its grass's blended pass with it
// (F7 test modes, F9: held #1 program 0A5854C39B6FD979, zen 0; user, 2026-11-27)
bool g_in_effects = false;
gpu::State g_ao_pending_state;  // the scene it is for

// the held particles drawn, in their order, each from its own copy of the vertices
// The render thread sends a draw's simple render states only where they were marked written since its last (blend,
// depth, texture stages): a held draw's are older, so all are marked for each, and again for the next live draw after
// them. Without that the particles took the world's last blend and textures (hard edged, wrong pictures, black
// triangles; user, 2026-11-13).
// The held particles drawn, in their order. Into mask (not null): alpha only, into the smoke mask the occlusion fades
// by (RunOcclusion), and kept held for their real draw
void DrawHeld(const gpu::Surface* mask) {
    static gpu::State masked;  // a copy of a held draw's state retargeted to the mask (large: not on the stack)
    for (size_t i = 0; i < g_held_n && g_backend; i++) {
        HeldDraw& h = *g_held[i];
        // into the mask only what covers what is behind it (dest INVSRCALPHA: smoke, dust). Light added (1/1) and
        // multiplied (0/301, 306/0) hides nothing: held after smoke, the muzzle flash's light went in and lifted the
        // AO off the ground ahead as a bright patch (F9 while firing; user, 2026-11-26)
        if (mask && h.state.simple[gpu::kMDestBlend / 4] != 0x303) continue;
        h.state.streams[0] = {UpVertices(h.vertices.data(), uint32_t(h.vertices.size())), h.stride};
        gpu::MarkAllSimple();
        // a texture header the game re-pointed since is put back as it was for the draw (night vision: the Humvee's
        // and lamps' beams drawn as flat green blocks; user, 2026-11-15)
        uint32_t now[4][5] = {};
        bool changed[4] = {};
        for (int t = 0; t < 4; t++) {
            uint32_t hd = h.state.textures[t];
            if (!hd) continue;
            for (int k = 0; k < 5; k++) now[t][k] = R32(hd + 4 * k);
            if (!std::memcmp(now[t], h.tex[t], sizeof(now[t]))) continue;
            changed[t] = true;
            static int told = 0;
            if (told++ < 4)
                LOGR("d3d8: held particle stage %d texture %08X: %08X %08X %08X %08X %08X -> %08X %08X %08X %08X %08X", t, hd, h.tex[t][0], h.tex[t][1], h.tex[t][2], h.tex[t][3], h.tex[t][4],
                     now[t][0], now[t][1], now[t][2], now[t][3], now[t][4]);
            for (int k = 0; k < 5; k++) W32(hd + 4 * k, h.tex[t][k]);
        }
        const gpu::State* st = &h.state;
        if (mask) {
            masked = h.state;
            masked.rt = *mask;
            masked.simple[gpu::kMColorWriteEnable / 4] = 0x01000000;  // alpha alone (bytes A R G B)
            // coverage, a + d (1 - a), whatever the particle's own blend: its SRCALPHA / INVSRCALPHA gave the alpha a
            // squared (a 30% puff 9%), and dense smoke of soft puffs hardly showed in the mask (AO through it on, trees
            // hidden by it off; user, 2026-11-26)
            constexpr uint32_t kBlendOne = 1, kBlendInvSrcAlpha = 0x303;
            masked.simple[gpu::kMBlendEnable / 4] = 1;
            masked.simple[gpu::kMSrcBlend / 4] = kBlendOne;
            masked.simple[gpu::kMDestBlend / 4] = kBlendInvSrcAlpha;
            st = &masked;
        }
        g_backend->Draw(*st, h.prim, 0, h.count,
                        h.indices.empty() ? nullptr : reinterpret_cast<const uint8_t*>(h.indices.data()));
        for (int t = 0; t < 4; t++)
            if (changed[t])
                for (int k = 0; k < 5; k++) W32(h.state.textures[t] + 4 * k, now[t][k]);
    }
    gpu::MarkAllSimple();
}

void ReleaseParticles() {
    FinishOcclusion();  // a pending occlusion first, under them
    if (!g_held_n) return;
    DrawHeld(nullptr);
    g_held_n = 0;
}

// A render target change: the held particles are drawn first. With ao_smoke_mask and smoke held while the occlusion
// is still to come, the world is done: it is worked out now, so the smoke goes into its mask. Ghost Recon 2 goes from
// its smoke straight to its bloom target: the puffs were drawn before the occlusion and AO showed through them in some
// views (F9: 'u4 > A 0'; user, 2026-11-26). A side pass on the scene's own depth buffer (another colour target, its
// water?) is not the world's end: the world and 25 more puffs came after it ('A F > o b2 n b2 > U T2 u25'), so then
// nothing is released (held draws keep their own target)
void LeaveTarget(uint32_t zs) {
    // the game's hooks place AO: the held draws keep their own targets until OcclusionEnd / WorldEnd
    if (g_world_hooked) return;
    bool ao_due = app::kGame.ao_smoke_mask && ((g_ao.armed && g_ao.frame == g_presents.load()) || g_ao_pending);
    if (ao_due && g_state.zs.data && zs && SurfaceOf(zs).data == g_state.zs.data) return;
    if (ao_due && g_held_n && g_ao.armed && g_draws - g_ao.draws >= kMinWorld)
        RunOcclusion();  // pending: laid with the mask by ReleaseParticles
    ReleaseParticles();
}

// a particle draw to hold until the occlusion: smoke or dust while the armed world is drawn
std::unordered_set<uint32_t> g_drawn_targets;  // colour targets drawn into (BeforeDraw), without the cached bit

bool HoldsParticle() {
    if (g_world_hooked && !g_in_effects) return false;  // the world's own blends drawn in place (g_in_effects)
    // With the game's hooks placing AO (g_world_hooked) the held draws wait until its effects are done, past target
    // changes: a draw reading a target the GPU drew is not held, its picture would be another by then. Ghost Recon
    // 2's water is built patch by patch in one offscreen target and laid over the frame by such a draw: held, the
    // river showed bare ground (user, 2026-11-27)
    if (g_world_hooked)
        for (int t = 0; t < 4; t++)
            if (uint32_t tx = g_state.textures[t]; tx && g_drawn_targets.count(R32(tx + 4) & 0x0FFFFFFF)) return false;
    bool blend = g_state.simple[gpu::kMBlendEnable / 4] != 0, zwrite = g_state.simple[gpu::kMZWriteEnable / 4] != 0;
    // D3DBLEND_ONE: light added, drawn at once, unless something is held already: then it is held too, in order. The
    // objective star is a dark star then its additive glow: the glow went first and the replayed dark one covered it
    // (a black star; user, 2026-11-13)
    bool additive = g_state.simple[gpu::kMDestBlend / 4] == 1;
    if (additive && !g_held_n) return false;
    // 2D drawn as ordinary draws (no depth test) is never held: the briefing map's animated path was replayed from
    // stale texture headers and stood still (user, 2026-11-15)
    constexpr uint32_t kCmpAlways = 0x207;
    bool program = g_state.vs && !g_state.vs->program.empty();
    bool untested = g_state.rs[gpu::kRsZEnable] == 0 || g_state.simple[gpu::kMZFunc / 4] == kCmpAlways;
    // ... but smoke through a 3D vertex program (not a screen space canvas one) is held without a depth test: Ghost
    // Recon 2's mortar smoke draws untested (its depth write flag on, which does nothing then), went before the AO
    // and was darkened by it, the trees behind looking ash covered (user, 2026-11-26)
    // Ghost Recon 2 draws that smoke through a screen space program, like its HUD (screen2d::ProgramCanvas): held all
    // the same (F9: 'not held: untested, program 1 canvas 1' x26). The HUD comes after the occlusion (its first flat
    // draw sets it off) and nothing is held after it, so what such a program draws while the world is still going is
    // effects (user, 2026-11-26)
    bool smoke3d = program;
    if (untested && !smoke3d) {
        static int told = 0;
        if (g_tracing && blend && told++ < 40)
            LOGR("draw trace:   not held: untested, program %d canvas %d", int(program),
                 int(program && gpu::screen2d::ProgramCanvas(g_state)));
        return false;
    }
    if (untested) zwrite = false;  // no depth test, no depth written
    // nor 2D under an orthographic projection (fixed function): screen2d places it in draw order, and the briefing
    // map's tunnel picture, replayed later, went 16:9 and 4:3 by turns (user, 2026-11-15)
    const auto& proj = g_state.transforms[3];  // D3DTS_PROJECTION
    if (!program && proj[3] == 0 && proj[7] == 0 && proj[11] == 0 && proj[15] == 1) return false;
    bool held = g_backend && blend && !zwrite && !gpu::IsPretransformed(g_state) && (g_ao.armed || g_ao_pending) &&
                g_ao.frame == g_presents.load() && g_draws - g_ao.draws >= kMinWorld;
    // F9: why a blended draw was not held (the smoke mask needs them held)
    if (g_tracing && blend && !held) {
        static int told = 0;
        if (told++ < 40)
            LOGR("draw trace:   not held: zwrite %d untested %d program %d canvas %d pretransformed %d armed %d frame %d "
                 "drawn %llu",
                 int(zwrite), int(untested), int(program), int(program && gpu::screen2d::ProgramCanvas(g_state)),
                 int(gpu::IsPretransformed(g_state)), int(g_ao.armed), int(g_ao.frame == g_presents.load()),
                 (unsigned long long)(g_draws - g_ao.draws));
    }
    return held;
}

// Each draw, before it goes: traced, and ambient occlusion goes in ahead of the first screen space draw after the
// world when no depth clear (for the weapon) has taken it yet (a frame without a weapon in view); the particles held
// meanwhile are drawn after it
void BeforeDraw(bool up) {
    bool screen = gpu::IsPretransformed(g_state);
    bool blend = g_state.simple[gpu::kMBlendEnable / 4] != 0, zwrite = g_state.simple[gpu::kMZWriteEnable / 4] != 0;
    // depth not tested (off, or D3DCMP_ALWAYS) nor written: 2D over the world, a HUD drawn as ordinary draws (this
    // game's), the end of the world as a screen space draw is. Without it a frame with no weapon (no depth clear) and
    // no screen space draw had no AO at all once particles stopped setting it off (training map; user, 2026-11-13)
    constexpr uint32_t kCmpAlways = 0x207;
    bool flat = !zwrite && (g_state.rs[gpu::kRsZEnable] == 0 || g_state.simple[gpu::kMZFunc / 4] == kCmpAlways);
    // a small world (a tunnel, the briefing room) is drawn in fewer than kWorldDraws: one that has gone on to its
    // blended draws is done all the same. Waiting for the count put the AO over the briefing map and after the
    // tunnel's depth writing haze, which flattened it there (AO coming and going by where one stood; user, 2026-11-15)
    if (g_ao.armed && !screen && !flat && blend && !zwrite) g_ao_blended = true;
    if (!screen && !flat && zwrite) {  // a cutscene draws its world in a letterbox (d3d::Letterbox)
        const auto& vp = g_state.viewport;
        if (vp.x == 0 && vp.w >= 600 && vp.y >= 20 && vp.h <= 420 && vp.y + vp.h <= 470) g_letterbox_at = g_presents.load() + 1;
    }
    if (g_ao.armed && !screen && zwrite && g_state.zs.data && g_ao_frames.count(g_state.rt.data & 0x0FFFFFFF)) {
        g_ao_scene = true;
        g_ao_rt = g_state.rt;
        g_ao_zs = g_state.zs;
        g_ao_vp = g_state.viewport;
    }
    // blended draws writing depth once particles are held: the world is done, and these (the tunnel's haze) flatten
    // the depth the AO reads, so it goes ahead of them (the floor's AO came and went by where one stood; 2026-11-15)
    // or once any blended draw went by (light added, not held: the warehouse's light shafts or glass, AO coming and
    // going as they covered the view; user, 2026-11-18)
    // A blended draw writing depth comes after the solid world in this game: from kAfterSolid draws on it sets AO off
    // whatever came before (a view filled by a wall near: 5 solid draws, then the glass or light shaft, and AO went
    // after it; user, 2026-11-18)
    // 4: the sky's own pass ahead of the world outdoors (1 or 2 draws, a layer among them, then a depth clear) took AO
    // when it was 2 (AO gone outside the warehouse; user, 2026-11-18)
    constexpr uint64_t kAfterSolid = 4;
    // not alpha tested: foliage (wheat, hay) is blended and writes depth too, but cut out, solid where drawn, and needs
    // the AO (AO gone from the grass and the bales coming and going once these started it; user, 2026-11-18)
    bool tested = g_state.simple[gpu::kMAlphaTestEnable / 4] != 0;
    // nor blended over (dest INVSRCALPHA): the desert's foliage is, interleaved with its cut out foliage (bushes with AO
    // or not by the view). The warehouse glass mixes otherwise (F9: M), light shafts add (L) (user, 2026-11-18)
    bool over = g_state.simple[gpu::kMDestBlend / 4] == 0x303;
    bool layer = blend && zwrite && !tested && !over && !screen && !flat;
    // after held particles, any blended layer writing depth, cut out or not: the tunnel's haze is alpha tested, after its
    // smoke (AO flattened under it again once alpha tested layers were left out; user, 2026-11-18)
    bool after = (layer && g_ao_blended) || (blend && zwrite && !screen && !flat && g_held_n > 0);
    // a flat draw laying a picture the game drew itself (a target as its texture) over the frame is a composite, not
    // 2D over the finished world: Ghost Recon 2's water, a patch at a time from its offscreen picture, set AO off ahead
    // of the grass drawn after it (grass without AO; user, 2026-11-21)
    if (g_state.rt.data) g_drawn_targets.insert(g_state.rt.data & 0x0FFFFFFF);
    const auto& targets = g_drawn_targets;
    bool composite = flat && !screen && g_state.textures[0] && targets.count(R32(g_state.textures[0] + 4) & 0x0FFFFFFF);
    if (!g_world_hooked && (screen || flat || layer || after) && !composite) {  // (hooked: the game's hooks place it)
        uint64_t drawn = g_draws - g_ao.draws;
        // with ao_smoke_mask only the world's end (2D over it, another target, a depth clear) works it out: a blended
        // depth writing draw (Ghost Recon 2's alpha cut foliage, near enough) set it off ahead of the near grass, whose
        // solid pass came after: AO on the grass went off and on by distance, and a bright patch ahead when firing
        // (F9 'U A T b2 U40' against 'U b2 U40 A'; user, 2026-11-26)
        bool end_only = app::kGame.ao_smoke_mask && !screen && !flat;
        if (g_ao.armed && !end_only &&
            (drawn >= kWorldDraws || ((g_ao_blended || after) && drawn >= kMinWorld) || (layer && drawn >= kAfterSolid)))
            RunOcclusion();
        // with ao_smoke_mask only 2D over the world (screen space or flat) ends it: a blended layer only sets the
        // occlusion's moment, the smoke after it is held on (and the pending occlusion laid with it at the end)
        if (!app::kGame.ao_smoke_mask || screen || flat) ReleaseParticles();
    }
    {  // XBE_WATCH_RT=<hex physical address>: the first draw into that target each frame, its textures and the vertex
       // constants c0..c40 that are set, for 300 frames: how an effect's inputs move from frame to frame
        static const uint32_t watch = [] {
            const char* v = std::getenv("XBE_WATCH_RT");
            return v ? uint32_t(std::strtoul(v, nullptr, 16)) : 0u;
        }();
        static uint64_t seen_frame = ~0ull;
        static int frames = 0;
        // with a depth buffer of its own (Ghost Recon 2 uses the water target's memory for shadows and a table too)
        if (watch && (g_state.rt.data & 0x0FFFFFFF) == (watch & 0x0FFFFFFF) && g_state.zs.data &&
            g_state.zs.data != g_state.rt.data && seen_frame != g_presents.load() &&
            frames < 300) {
            seen_frame = g_presents.load();
            frames++;
            std::string cs;
            for (int r = 0; r <= 40; r++) {
                const auto& v = g_state.vsc[r];  // hardware numbering, as c[r] in the generated HLSL
                if (!v[0] && !v[1] && !v[2] && !v[3]) continue;
                char b[80];
                std::snprintf(b, sizeof b, " hw%d=(%.3g %.3g %.3g %.3g)", r, v[0], v[1], v[2], v[3]);
                cs += b;
            }
            LOGR("watch: frame %llu tex %08X %08X %08X %08X%s", (unsigned long long)seen_frame, g_state.textures[0],
                 g_state.textures[1], g_state.textures[2], g_state.textures[3], cs.c_str());
        }
        // and every draw into it: the data its four textures point at, one line a frame (a header re-pointed at
        // another picture each frame shows here)
        static std::string line;
        static uint64_t line_frame = ~0ull;
        static int lines = 0;
        if (watch && (g_state.rt.data & 0x0FFFFFFF) == (watch & 0x0FFFFFFF) && g_state.zs.data &&
            g_state.zs.data != g_state.rt.data && lines < 300) {
            if (line_frame != g_presents.load()) {
                if (!line.empty()) LOGR("watch data: frame %llu%s", (unsigned long long)line_frame, line.c_str());
                line.clear();
                line_frame = g_presents.load();
                lines++;
            }
            char b[64];
            std::snprintf(b, sizeof b, " |");
            line += b;
            for (int t = 0; t < 4; t++) {
                uint32_t h = g_state.textures[t];
                std::snprintf(b, sizeof b, " %08X", h ? R32(h + 4) : 0);
                line += b;
            }
            const auto& h4 = g_state.vsc[4];  // hw 4: the eye position the reflection programs read (c[4])
            std::snprintf(b, sizeof b, " hw4=(%g %g %g)", h4[0], h4[1], h4[2]);
            line += b;
            const auto& h7 = g_state.vsc[7];  // hw 7: the water programs' ripple map scale (c[7])
            std::snprintf(b, sizeof b, " hw7=(%g %g %g %g)", h7[0], h7[1], h7[2], h7[3]);
            line += b;
            // the reflection pass (a cube at stage 3), once a frame for 40 frames: how stage 0's ripple map is
            // sampled (format dword, filters, LOD bias, max mip, anisotropy) and the first vertices' v9 (its uv)
            static int samp_lines = 0;
            static uint64_t samp_frame = ~0ull;
            uint32_t h0 = g_state.textures[0];
            if (h0 && samp_lines < 80) {  // every pass, the first frames
                samp_frame = g_presents.load();
                samp_lines++;
                const auto& ts = g_state.tss[0];
                std::string v9;
                if (auto vs = g_state.vs) {
                    const auto& in = vs->inputs[9];
                    char c[96];
                    std::snprintf(c, sizeof c, " v9 stream %d off %u type %X stride %u base %u:", in.stream, in.offset,
                                  in.type, in.stream >= 0 ? g_state.streams[in.stream].stride : 0, g_state.base_vertex);
                    v9 = c;
                    // every input: register stream/offset/type, and vertex 0's first dword there (v1-v3: the
                    // reflection's packed tangent basis)
                    for (int r = 0; r < 16; r++) {
                        const auto& ir = vs->inputs[r];
                        if (ir.stream < 0) continue;
                        const auto& st = g_state.streams[ir.stream];
                        uint32_t d = st.vb ? R32(mem::VirtualFromPhysical(R32(st.vb + 4) & 0x7FFFFFFF) +
                                                 g_state.base_vertex * st.stride + ir.offset)
                                           : 0;
                        std::snprintf(c, sizeof c, " [v%d s%d+%u t%X st%u %08X]", r, ir.stream, ir.offset, ir.type,
                                      st.stride, d);
                        v9 += c;
                    }
                    {  // stage 0's colour sign flags, and a DXT1 stage 0's colour range (its endpoints' R G B)
                        std::snprintf(c, sizeof c, " colorsign0 %X", ts[gpu::kTssColorSign]);
                        v9 += c;
                        uint32_t fmt = R32(h0 + 12), lu = (fmt >> 20) & 0xF, lv = (fmt >> 24) & 0xF;
                        if (((fmt >> 8) & 0xFF) == 0x0C && lu >= 2 && lv >= 2) {
                            uint32_t data = mem::VirtualFromPhysical(R32(h0 + 4) & 0x7FFFFFFF);
                            uint32_t blocks = (1u << (lu - 2)) * (1u << (lv - 2));
                            int lo[3] = {255, 255, 255}, hi[3] = {0, 0, 0};
                            double sum[3] = {}, sq[3] = {};
                            for (uint32_t k = 0; k < blocks; k++) {
                                uint32_t w = R32(data + k * 8);
                                for (int e = 0; e < 2; e++) {
                                    uint32_t v = e ? w >> 16 : w & 0xFFFF;
                                    int ch[3] = {int(((v >> 11) & 31) * 255 / 31), int(((v >> 5) & 63) * 255 / 63),
                                                 int((v & 31) * 255 / 31)};
                                    for (int q = 0; q < 3; q++) {
                                        lo[q] = std::min(lo[q], ch[q]), hi[q] = std::max(hi[q], ch[q]);
                                        sum[q] += ch[q], sq[q] += double(ch[q]) * ch[q];
                                    }
                                }
                            }
                            double n = blocks * 2.0;
                            for (int q = 0; q < 3; q++) {
                                double m = sum[q] / n;
                                std::snprintf(c, sizeof c, " %c %d..%d mean %.1f sd %.1f", "RGB"[q], lo[q], hi[q], m,
                                              std::sqrt(std::max(0.0, sq[q] / n - m * m)));
                                v9 += c;
                            }
                        }
                    }
                    if (in.stream >= 0 && g_state.streams[in.stream].vb) {
                        const auto& st = g_state.streams[in.stream];
                        uint32_t at = mem::VirtualFromPhysical(R32(st.vb + 4) & 0x7FFFFFFF);
                        for (uint32_t k = 0; k < 4; k++) {
                            uint32_t p = at + (g_state.base_vertex + k) * st.stride + in.offset;
                            uint32_t a = R32(p), b2 = R32(p + 4);
                            float fa, fb;
                            std::memcpy(&fa, &a, 4);
                            std::memcpy(&fb, &b2, 4);
                            std::snprintf(c, sizeof c, " (%08X %08X = %g %g)", a, b2, fa, fb);
                            v9 += c;
                        }
                    }
                }
                LOGR("watch sampler: frame %llu t0 %08X t3 %08X hw7 %g %g fmt %08X size %08X filters mag %u min %u mip %u bias %08X maxmip %u "
                     "aniso %u addr %u %u%s",
                     (unsigned long long)samp_frame, R32(h0 + 4), g_state.textures[3] ? R32(g_state.textures[3] + 4) : 0,
                     g_state.vsc[7][0], g_state.vsc[7][1], R32(h0 + 12), R32(h0 + 16), ts[gpu::kTssMagFilter],
                     ts[gpu::kTssMinFilter], ts[gpu::kTssMipFilter], ts[gpu::kTssMipLodBias], ts[gpu::kTssMaxMipLevel],
                     ts[gpu::kTssMaxAnisotropy], ts[gpu::kTssAddressU], ts[gpu::kTssAddressV], v9.c_str());
            }
        }
    }
    if (!g_tracing) return;
    // F9 detail: each draw's shader, first texture (header, format dword, size dword) and the states that hide 2D
    // (blend, alpha test, color write, depth), to find a draw that goes in but shows nothing
    {
        // the first draws, then the ones a frame ends with (2D, blended, memory draws: post effects, HUD)
        if ((g_trace_lines < 40 || ((screen || flat || up || blend) && g_trace_lines < 200)) && ++g_trace_lines) {
            uint32_t t0 = g_state.textures[0];
            LOGR("draw trace: %s%s%s vs %08X tex %08X fmt %08X size %08X blend %u %X/%X alphatest %u func %X ref %X "
                 "colorwrite %X z %u/%X zwrite %u cull %X",
                 up ? "up" : "vb", screen ? " screen" : "", flat ? " flat" : "", g_state.vs_handle, t0, t0 ? R32(t0 + 12) : 0,
                 t0 ? R32(t0 + 16) : 0, uint32_t(blend), g_state.simple[gpu::kMSrcBlend / 4],
                 g_state.simple[gpu::kMDestBlend / 4], g_state.simple[gpu::kMAlphaTestEnable / 4],
                 g_state.simple[gpu::kMAlphaFunc / 4], g_state.simple[gpu::kMAlphaRef / 4],
                 g_state.simple[gpu::kMColorWriteEnable / 4], g_state.rs[gpu::kRsZEnable], g_state.simple[gpu::kMZFunc / 4],
                 uint32_t(zwrite), g_state.rs[gpu::kRsCullMode]);
            auto vs = g_state.vs;
            auto ps = g_state.ps;
            LOGR("draw trace:   vs program %zu instr, decl %zu, hash %016llX; ps %08X combiners %08X final %08X %08X",
                 vs ? vs->program.size() / 4 : 0, vs ? vs->decl.size() : 0, vs ? (unsigned long long)vs->hash : 0ull,
                 ps ? ps->handle : 0, ps ? ps->def[0] : 0, ps ? ps->def[0x48 / 4] : 0, ps ? ps->def[0x4C / 4] : 0);
            if (vs && !vs->program.empty()) {  // the program as the runtime runs it, once per program, and its constants
                static std::set<uint64_t> shown;
                if (shown.insert(vs->hash).second) {
                    std::string src = gpu::VertexProgramHlsl(vs->program, 0xFFFF);
                    size_t p = src.find("main(");
                    LOGR("draw trace:   vs %016llX hlsl:\n%s", (unsigned long long)vs->hash,
                         src.substr(p == std::string::npos ? 0 : (p > 400 ? p - 400 : 0)).c_str());
                }
            }
            {
                std::string cs;
                int shown_c = 0;
                for (int r = 0; r < 192 && shown_c < 24; r++) {
                    const auto& v = g_state.vsc[r];
                    if (!v[0] && !v[1] && !v[2] && !v[3]) continue;
                    char b[96];
                    std::snprintf(b, sizeof b, " c%d=(%g %g %g %g)", r - 96, v[0], v[1], v[2], v[3]);
                    cs += b;
                    shown_c++;
                }
                LOGR("draw trace:   vs constants (xbox numbering):%s", cs.c_str());
            }
            {  // fog: on, table mode, start, end, density (floats), colour; c13 (the world programs' fog range)
                auto fl = [](uint32_t b) { float f; std::memcpy(&f, &b, 4); return f; };
                const auto& c13 = g_state.vsc[96 + 13];
                LOGR("draw trace:   fog %u table %u start %g end %g density %g color %08X; c13=(%g %g %g %g)",
                     g_state.rs[gpu::kRsFogEnable], g_state.rs[gpu::kRsFogTableMode], fl(g_state.rs[gpu::kRsFogStart]),
                     fl(g_state.rs[gpu::kRsFogEnd]), fl(g_state.rs[gpu::kRsFogDensity]), g_state.rs[gpu::kRsFogColor],
                     c13[0], c13[1], c13[2], c13[3]);
            }
            const auto& t = g_state.tss[0];
            LOGR("draw trace:   stage0 color op %u args %X %X alpha op %u args %X %X alphakill %u colorkey %u; stage1 color op %u alpha op %u",
                 t[gpu::kTssColorOp], t[gpu::kTssColorArg1], t[gpu::kTssColorArg2], t[gpu::kTssAlphaOp], t[gpu::kTssAlphaArg1],
                 t[gpu::kTssAlphaArg2], t[gpu::kTssAlphaKill], t[gpu::kTssColorKeyOp], g_state.tss[1][gpu::kTssColorOp],
                 g_state.tss[1][gpu::kTssAlphaOp]);
        }
        // past the line limit: each program not yet shown, its code and every constant, once (a pass late in the
        // frame, Ghost Recon 2's grass among them, was never shown)
        auto vs = g_state.vs;
        static std::set<uint64_t> late;
        if (g_tracing && vs && !vs->program.empty() && g_trace_lines >= 40 && late.insert(vs->hash).second) {
            std::string src = gpu::VertexProgramHlsl(vs->program, 0xFFFF);
            // whole, with every constant, in a file of its own (a log line is cut short): programs\<hash>.hlsl
            src += "\n// constants (hardware numbering, D3D = this - 96):\n";
            for (int r = 0; r < 192; r++) {
                const auto& v = g_state.vsc[r];
                if (!v[0] && !v[1] && !v[2] && !v[3]) continue;
                char b[128];
                std::snprintf(b, sizeof b, "// c[%d] = (%g, %g, %g, %g)\n", r, v[0], v[1], v[2], v[3]);
                src += b;
            }
            std::error_code ec;
            auto dir = app::ExeDir() / "programs";
            std::filesystem::create_directories(dir, ec);
            char name[40];
            std::snprintf(name, sizeof name, "%016llX.hlsl", (unsigned long long)vs->hash);
            if (FILE* f = _wfopen((dir / name).c_str(), L"w")) {
                fwrite(src.data(), 1, src.size(), f);
                fclose(f);
            }
            LOGR("draw trace: late program %016llX (%s, blend %u, zwrite %u, tex %08X): programs\\%s",
                 (unsigned long long)vs->hash, up ? "up" : "vb", uint32_t(blend), uint32_t(zwrite),
                 g_state.textures[0] ? R32(g_state.textures[0] + 4) : 0, name);
        }
    }
    // vertex buffer draws: o opaque, B blended writing depth, b blended not, n neither; DrawVerticesUP's (particles
    // and the like): u blended not writing depth, U any other; h screen space, f flat (no depth test nor write)
    if (screen) Trace('h');
    else if (flat) Trace('f');
    else if (up) Trace(blend && !zwrite ? 'u' : 'U');
    // B written depth, blended, not alpha tested, by its blend: B over (dest INVSRCALPHA), L light added (dest ONE), M
    // another (modulate and the like); T alpha tested
    else if (blend && zwrite && !tested) {
        uint32_t dest = g_state.simple[gpu::kMDestBlend / 4];
        Trace(dest == 0x303 ? 'B' : dest == 1 ? 'L' : 'M');
    } else Trace(blend ? (zwrite ? 'T' : 'b') : (zwrite ? 'o' : 'n'));
    // F9: the vertex programs' fog ranges this frame (c13, hardware numbering: x start, y end, as the world programs
    // keep it in Ghost Recon 2), each with its draws and the first draw's letter: which draws fog how far out
    if (g_tracing && g_state.vs && !g_state.vs->program.empty()) {
        float s = g_state.vsc[13][0], e = g_state.vsc[13][1];
        auto& f = g_trace_fog[{s, e}];
        if (!f.draws) f.letter = g_trace_last, f.hash = g_state.vs->hash;
        f.draws++;
    }
}

// a game hook told each screen space draw's box (pixels of the game's frame), for its menus (d3d::OnScreenDraw)
d3d::ScreenDrawFn g_screen_fn = nullptr;

void Extra2d(uint32_t prim, uint32_t start, uint32_t count);  // below DrawUp: GameInfo::extra_2d

// the box of a screen space (XYZRHW) draw's vertices from stream 0: positions are its first four floats
void ReportScreenBox(uint32_t start, uint32_t count, const uint16_t* indices) {
    if (!g_screen_fn || !count || !gpu::IsPretransformed(g_state)) return;
    const auto& s = g_state.streams[0];
    if (!s.vb || s.stride < 16) return;
    uint32_t data = mem::VirtualFromPhysical(R32(s.vb + 4));
    if (!data) return;
    d3d::ScreenDraw d{1e30f, 1e30f, -1e30f, -1e30f};
    // the texture coordinates: an FVF's, past the position (16 bytes) and any diffuse and specular colours
    uint32_t fvf = gpu::IsShaderHandle(g_state.vs_handle) ? 0 : g_state.vs_handle;
    uint32_t uv_at = 16 + ((fvf & 0x40) ? 4 : 0) + ((fvf & 0x80) ? 4 : 0);
    d.uv = fvf && ((fvf >> 8) & 0xF) >= 1 && uv_at + 8 <= s.stride;
    d.fvf = fvf;
    d.stride = s.stride;
    for (uint32_t k = 0; k < 2 && k < count; k++) {
        uint32_t v = indices ? indices[k] : start + k;
        const float* p = static_cast<const float*>(HostPtr(data + v * s.stride));
        for (uint32_t j = 0; j < 12 && j * 4 < s.stride; j++) d.raw[k][j] = p[j];
    }
    d.u0 = d.v0 = 1e30f;
    d.u1 = d.v1 = -1e30f;
    for (uint32_t i = 0; i < count && i < 4096; i++) {
        uint32_t v = indices ? indices[i] : start + i;
        const float* p = static_cast<const float*>(HostPtr(data + v * s.stride));
        d.x0 = std::min(d.x0, p[0]);
        d.y0 = std::min(d.y0, p[1]);
        d.x1 = std::max(d.x1, p[0]);
        d.y1 = std::max(d.y1, p[1]);
        if (d.uv) {
            const float* t = static_cast<const float*>(HostPtr(data + v * s.stride + uv_at));
            d.u0 = std::min(d.u0, t[0]);
            d.v0 = std::min(d.v0, t[1]);
            d.u1 = std::max(d.u1, t[0]);
            d.v1 = std::max(d.v1, t[1]);
        }
    }
    if (uint32_t tex = g_state.textures[0]) {  // D3DPixelContainer: Format +0xC, its USIZE and VSIZE log2 at bits 20 and 24
        uint32_t format = R32(tex + 0xC);
        d.texture = tex;
        d.tex_width = 1u << ((format >> 20) & 0xF);
        d.tex_height = 1u << ((format >> 24) & 0xF);
    }
    if (d.x0 <= d.x1) g_screen_fn(d);
}

// at Swap: the traced frame into the log, and the next one traced when asked
void TraceSwap() {
    if (g_tracing) {
        TraceFlush();
        g_trace_last = 0;
        LOGR("frame trace: %s", g_trace.c_str());
        for (const auto& [range, f] : g_trace_fog)
            LOGR("frame trace: fog c13 %.1f..%.1f: %u draws, the first %c (program %016llX)", range.first, range.second,
                 f.draws, f.letter ? f.letter : '?', (unsigned long long)f.hash);
        g_trace_fog.clear();
        g_trace.clear();
        g_tracing = false;
    }
    if (g_trace_asked.exchange(false)) g_tracing = true, g_trace_lines = 0, g_stack_seen.clear();
}

// The smoke mask: the particles held for after the occlusion drawn first, alpha alone, into a frame sized surface of
// their own; the occlusion's darkening fades by it, so none shows through dense smoke. Smoke drawn over the AO alone
// let it through wherever the smoke was not opaque: Ghost Recon 2's trees behind mortar smoke looked soot covered
// (user, 2026-11-26)
// the mask surface for this frame's scene: made at its size, cleared at its first use in a frame (null: not usable)
uint32_t g_mask_frame = 0;  // g_presents + 1 when the mask was last cleared
const gpu::Surface* MaskFor(const gpu::Surface& rt) {
    static uint32_t hdr = 0, w = 0, h = 0;
    static gpu::Surface mask;
    uint32_t rw = (rt.size & 0xFFF) + 1, rh = ((rt.size >> 12) & 0xFFF) + 1;
    if (!rt.data || rw < 64 || rh < 64) {
        LOG_FIRST(2, "d3d8: smoke mask: scene surface %08X size %08X not usable", rt.data, rt.size);
        return nullptr;
    }
    if (!hdr || w != rw || h != rh) {
        constexpr uint32_t kLinA8R8G8B8 = 0x12;
        hdr = NewSurface(rw, rh, kLinA8R8G8B8, 4);  // a size change leaks the old one, rare
        w = rw, h = rh;
        mask = SurfaceOf(hdr);
        g_mask_frame = 0;
        LOGR("d3d8: smoke mask %ux%u", rw, rh);
    }
    if (g_mask_frame != g_presents.load() + 1) {
        g_mask_frame = g_presents.load() + 1;
        static gpu::State clear;
        clear = g_state;
        clear.rt = mask;
        clear.zs = {};
        constexpr uint32_t kClearColour = 0xF0;  // D3DCLEAR_TARGET
        g_backend->Clear(clear, 0, nullptr, kClearColour, 0, 1.0f, 0);
        gpu::MarkAllSimple();
    }
    return &mask;
}

// a draw's state retargeted to the mask: alpha alone, coverage blend a + d (1 - a) (DrawHeld, MaskAlso)
void ToMask(gpu::State& st, const gpu::Surface& mask) {
    st.rt = mask;
    st.simple[gpu::kMColorWriteEnable / 4] = 0x01000000;  // alpha alone (bytes A R G B)
    constexpr uint32_t kBlendOne = 1, kBlendInvSrcAlpha = 0x303;
    st.simple[gpu::kMBlendEnable / 4] = 1;
    st.simple[gpu::kMSrcBlend / 4] = kBlendOne;
    st.simple[gpu::kMDestBlend / 4] = kBlendInvSrcAlpha;
}

const gpu::Surface* SmokeMask(const gpu::Surface& rt) {
    const gpu::Surface* mask = MaskFor(rt);
    if (mask) DrawHeld(mask);
    return mask;
}

// Smoke drawn in place (vertex buffer or push buffer draws, not held) while the occlusion is armed or pending
// (ao_smoke_mask): drawn into the mask as well. Ghost Recon 2's mortar smoke is partly such draws, before the
// occlusion's moment: the held puffs alone left frames where AO leaked through strongly (user, 2026-11-26). Only
// blends over (dest INVSRCALPHA), not writing depth, through a vertex program: the world's multiply passes (shadows)
// and the HUD are left out
void MaskAlso(uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (g_world_hooked && !g_in_effects) return;  // the world's own blends: not smoke (g_in_effects)
    if (!app::kGame.ao_smoke_mask || !g_backend || !(g_ao.armed || g_ao_pending) || g_ao.frame != g_presents.load())
        return;
    bool blend = g_state.simple[gpu::kMBlendEnable / 4] != 0;
    bool zen = g_state.rs[gpu::kRsZEnable] != 0;
    bool zwrite = zen && g_state.simple[gpu::kMZWriteEnable / 4] != 0;
    bool over = g_state.simple[gpu::kMDestBlend / 4] == 0x303;
    bool program = g_state.vs && !g_state.vs->program.empty();
    if (!blend || zwrite || !over || !program || gpu::IsPretransformed(g_state) || g_draws - g_ao.draws < kMinWorld)
        return;
    const gpu::Surface* mask = MaskFor(g_ao_scene ? g_ao_rt : g_state.rt);
    if (!mask) return;
    static gpu::State masked;
    masked = g_state;
    ToMask(masked, *mask);
    Trace('m');  // F9: drawn into the smoke mask as well
    gpu::MarkAllSimple();
    g_backend->Draw(masked, prim, start, count, indices);
    gpu::MarkAllSimple();
}

void RunOcclusion() {
    if (g_ao.armed && g_ao.frame == g_presents.load() && g_backend) {
        g_ao.armed = false;
        Trace('A');
        bool other = g_ao_scene && (g_state.rt.data != g_ao_rt.data || g_state.zs.data != g_ao_zs.data);
        static gpu::State scene;
        scene = g_state;
        if (other) {
            scene.rt = g_ao_rt;
            scene.zs = g_ao_zs;
            scene.viewport = g_ao_vp;
        }
        if (app::kGame.ao_smoke_mask) {
            // worked out now, from the world's depth; laid over the scene at the world's end (FinishOcclusion, from
            // ReleaseParticles), the particles held up to then making the smoke mask
            g_backend->Occlusion(scene, g_ao.p, nullptr, 1);
            g_ao_pending_state = scene;
            g_ao_pending = true;
            return;
        }
        const gpu::Surface* smoke = g_held_n ? SmokeMask(scene.rt) : nullptr;
        g_backend->Occlusion(scene, g_ao.p, smoke);
    }
    ReleaseParticles();  // over the occluded world
}

void FinishOcclusion() {
    if (!g_ao_pending || !g_backend) return;
    g_ao_pending = false;
    // the mask when anything went into it this frame: held particles, or smoke drawn in place (MaskAlso)
    bool masked = g_mask_frame == g_presents.load() + 1;
    const gpu::Surface* smoke = g_held_n || masked ? SmokeMask(g_ao_pending_state.rt) : nullptr;
    Trace(smoke ? 'F' : '0');  // F9: the occlusion laid over the scene, with the smoke mask (F) or none (0)
    g_backend->Occlusion(g_ao_pending_state, g_ao.p, smoke, 2);
}

// The video overlay (UpdateOverlay, used by XMV movies): the console scans it out over the frame buffer. Its latest
// frame, decoded to a linear X8R8G8B8 surface, takes the frame buffer's place at Swap while it is being updated.
// It stays up from an update until EnableOverlay(FALSE), as on the console: a movie holding a still picture (a rating
// screen) sends no frame for seconds, and any timeout shows the frame buffer through it.
uint32_t g_overlay = 0, g_overlay_w = 0, g_overlay_h = 0;
bool g_overlay_on = false;
uint32_t g_overlay_swaps = 0;  // g_presents at the last update

bool OverlayActive() { return g_overlay && g_overlay_on; }
}  // namespace

// (enable): FALSE hides the overlay at once
HLE_STDCALL(D3DDevice_EnableOverlay, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (!a[0]) g_overlay_on = false;
    return 0;
}

HLE_STDCALL(D3DDevice_Swap, 1) {
    app::WaitWhileUnfocused();  // a focus pause: the game waits here, its clocks and sound stopped
    app::SplashFirstFrame();
    // handed over from the previous instance: the window opens on the second frame, the first picture with
    // anything drawn over it right after
    if (app::HandingOver() && g_presents >= 2) {
        {
            std::lock_guard<std::recursive_mutex> lock(g_lock);
            if (g_backend) g_backend->Flush();
        }
        app::FinishHandover();
    }
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    ReleaseParticles();  // none left behind into the next frame
    g_world_hooked = false;  // nor the hooks' hold (a WorldEnd missed)
    g_in_effects = false;
    TraceSwap();
    g_presents++;
    g_state.canvas3d = false;  // a hook marks it again with the frame's HUD camera
    // the kept display is shown until the title presents its own
    kernel::SetSavedDataAddress(0);
    // the ramp an inlined SetGammaRamp left for the vertical blank that shows this swap
    if (g_backend && XDK_CDevice_GammaPending != xdk::kUnknown && XDK_CDevice_GammaRamps != xdk::kUnknown) {
        uint32_t i = Dev(kDevSwapCount) & 1;
        if (Dev(XDK_CDevice_GammaPending + i * 4) == 1) {
            SetDev(XDK_CDevice_GammaPending + i * 4, 0);
            g_backend->SetGamma(static_cast<const uint8_t*>(HostPtr(kDevice + XDK_CDevice_GammaRamps + i * 0x300)));
        }
    }
    Walk(Dev(kDevPush));  // reports asked for at the end of the frame
    if (g_backend) g_backend->Present(SurfaceOf(OverlayActive() ? g_overlay : g_buffers[1]));
    if (uint32_t shown = SurfaceOf(g_buffers[1]).data) g_ao_frames.insert(shown & 0x0FFFFFFF);
    // D3DSWAPEFFECT_COPY: the console copies the back buffer to the front buffer, so the front buffer holds the frame
    // shown. Rainbow Six 3's tear gas lays it over the next frame, partly transparent (trails, a haze); never drawn
    // here it was black and the gas only darkened the screen (user, 2026-12-16)
    if (g_swap_copy && g_backend && g_buffer_count > 1 && g_buffers[0] != g_buffers[1])
        g_backend->Copy(SurfaceOf(g_buffers[1]), SurfaceOf(g_buffers[0]), 0, 0, 0, g_ms_x * g_bb_x, g_ms_y * g_bb_y);
    app::Pace();
    // like the XDK, the surfaces stay put and their memory rotates: titles keep back buffer pointers and copy its data.
    // D3DSWAPEFFECT_COPY (and COPY_VSYNC) keeps the back buffer as it was instead: Rainbow Six 3's first loading
    // screen draws its picture once and changes it a few columns a swap with the CPU, so rotating showed the other,
    // empty buffer every other frame (a hard flicker, 2026-12-05)
    if (!g_swap_copy) {
        uint32_t last = g_buffers[g_buffer_count - 1], data = R32(last + 4), lk = R32(last + 8);
        for (uint32_t i = g_buffer_count - 1; i > 0; i--) {
            W32(g_buffers[i] + 4, R32(g_buffers[i - 1] + 4));
            W32(g_buffers[i] + 8, R32(g_buffers[i - 1] + 8));
        }
        W32(g_buffers[0] + 4, data);
        W32(g_buffers[0] + 8, lk);
    }
    g_state.rt = SurfaceOf(Dev(kDevRenderTarget));
    uint32_t n = Dev(kDevSwapCount) + 1;
    SetDev(kDevSwapCount, n);
    return n;
}

namespace d3d {
uint32_t Presents() { return g_presents.load(); }

void ArmOcclusion(const float* m, bool gtao) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    // a perspective projection only (row vectors: m23 = 1, m33 = 0)
    if (!g_backend || m[11] != 1.0f || m[15] != 0.0f || !m[0] || !m[5]) return;
    g_ao_blended = false;
    g_ao_scene = false;
    g_ao = {true, g_presents.load(), g_draws, {1 / m[0], 1 / m[5], m[8], m[9], m[14], m[10], 0, 0, 0, gtao ? 1.0f : 0.0f}};
    g_ao_clears = 0;
    Trace('C');
}

bool Letterbox() {
    uint32_t now = g_presents.load() + 1;
    return g_letterbox_at && now - g_letterbox_at <= 1;
}

void TraceFrame() {
    g_trace_asked = true;
    gpu::screen2d::Trace();
}

void OnScreenDraw(ScreenDrawFn fn) { g_screen_fn = fn; }

// d3d::CapturePushes: EndPush appends each block here, its length in dwords then its dwords (null: none)
std::vector<uint32_t>* g_push_capture = nullptr;
void CapturePushes(std::vector<uint32_t>* out) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_push_capture = out;
}

void TraceMark(const char* label) { TraceMarkImpl(label); }

// a vertex shader constant as last set (hardware numbering: D3D register + 96)
void VertexConstant(uint32_t reg, float out[4]) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    for (int i = 0; i < 4; i++) out[i] = reg < 192 ? g_state.vsc[reg][i] : 0.0f;
}

void FogByDepth(bool on, float start, float end, uint32_t colour) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_state.fog_depth = on;
    g_state.fog_depth_start = start;
    g_state.fog_depth_end = end;
    g_state.fog_depth_color = colour;
}

uint32_t RenderState(uint32_t rs) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    return rs < g_state.rs.size() ? g_state.rs[rs] : 0;
}

void Occlusion() {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    RunOcclusion();
}

// AO placed by the game's own structure (a hook on its view renderer and on the effects after its world): no
// guessing the world's end from draw patterns, which smoke, grass, foliage, water passes and muzzle flashes each
// fooled in turn (Ghost Recon 2, 2026-11-13..27)
void WorldBegin() {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_world_hooked = true;
}
void OcclusionBegin() {  // the world is drawn: AO worked out now (with ao_smoke_mask laid at OcclusionEnd)
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_in_effects = true;
    if (g_ao.armed && g_ao.frame == g_presents.load()) RunOcclusion();
}
void OcclusionEnd() {  // the effects are drawn: AO laid under their mask, the held effects over it
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_in_effects = false;
    ReleaseParticles();
}
void WorldEnd() {  // the view is done: AO if the effects' hook never came, then the rules again (menus, cutscenes)
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_in_effects = false;
    if (g_ao.armed && g_ao.frame == g_presents.load()) RunOcclusion();
    ReleaseParticles();
    g_world_hooked = false;
}

// UpdateOverlay's frame: Swap shows it while it keeps coming. A title that does not swap during the movie gets it
// presented here.
void PresentOverlay(uint32_t surface) {
    if (!surface) return;
    gpu::TextureDesc d;
    if (!gpu::Describe(surface, d)) {
        LOG_FIRST(8, "d3d: overlay surface %08X not described", surface);
        return;
    }
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (!g_backend) return;
    if (!g_overlay || g_overlay_w != d.width || g_overlay_h != d.height) {
        g_overlay = NewSurface(d.width, d.height, 0x1E, 4);  // LIN_X8R8G8B8; a size change leaks the old one, rare
        g_overlay_w = d.width;
        g_overlay_h = d.height;
        LOGI("d3d: overlay %ux%u format %X shown as frames", d.width, d.height, d.format);
    }
    std::vector<uint8_t> px;
    uint32_t pitch = 0;
    gpu::DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(HostPtr(d.data)), nullptr, px, pitch);
    uint32_t dst = mem::VirtualFromPhysical(R32(g_overlay + 4)), dst_pitch = ((d.width * 4 + 63) & ~63u);
    uint8_t* o = static_cast<uint8_t*>(HostPtr(dst));
    for (uint32_t y = 0; y < d.height; y++) std::memcpy(o + size_t(y) * dst_pitch, &px[size_t(y) * pitch], d.width * 4);
    gpu::MarkDirty(g_overlay);
    bool swapping = OverlayActive() && g_presents != g_overlay_swaps;
    g_overlay_on = true;
    g_overlay_swaps = g_presents;
    if (!swapping) g_backend->Present(SurfaceOf(g_overlay));
}
}  // namespace d3d

HLE_STDCALL(D3DDevice_Clear, 6) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    const uint8_t* rects = a[0] && a[1] ? static_cast<const uint8_t*>(HostPtr(a[1])) : nullptr;
    constexpr uint32_t kClearZFlag = 1;  // D3DCLEAR_ZBUFFER
    // a clear of another depth buffer than the world's (Ghost Recon 2's 300x300 shadow map, its own depth, mid world:
    // AO ran there, before the grass, and the grass had none; user, 2026-11-21) neither ends the world nor lets the
    // held particles go
    bool other = g_ao_scene && g_state.zs.data != g_ao_zs.data;
    if ((a[2] & kClearZFlag) && !other) {
        Trace('Z');
        // the world is drawn: enough draws for one, not a sky pass ahead of it
        g_ao_clears++;
        if (g_ao.armed && !g_world_hooked && g_draws - g_ao.draws >= app::kGame.ao_world_draws) RunOcclusion();
    }
    if (!other && !g_world_hooked) ReleaseParticles();  // any clear: they belong to what was drawn before it
    if (g_backend) g_backend->Clear(g_state, a[0], rects, a[2], a[3], ArgF(a, 4), a[5]);
    return 0;
}

// (pp): the frame buffers pp asks for, the targets on them and cleared, as the library's Reset leaves the device.
// The device's references move back to the frame buffers first, so kept ones hold theirs as CreateDevice made them.
HLE_STDCALL(D3DDevice_Reset, 1) {
    constexpr uint32_t kClearTargetAndZ = 3;
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    ApplyRenderTarget(ctx, g_buffers[1], g_depth);
    SetFrameBuffers("Reset", a[0]);
    if (g_backend) g_backend->Clear(g_state, 0, nullptr, kClearTargetAndZ, 0, 1.0f, 0);
    return 0;
}

HLE_STDCALL(D3DDevice_CopyRects, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    bool frame = std::find(g_buffers.begin(), g_buffers.end(), a[0]) != g_buffers.end();
    float kx = frame ? g_ms_x * g_bb_x : 1, ky = frame ? g_ms_y * g_bb_y : 1;
    if (g_backend) g_backend->Copy(SurfaceOf(a[0]), SurfaceOf(a[3]), a[2], a[1], a[4], kx, ky);
    return 0;
}

void d3d::CurrentViewport(uint32_t v[4]) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    v[0] = g_state.viewport.x, v[1] = g_state.viewport.y, v[2] = g_state.viewport.w, v[3] = g_state.viewport.h;
}

HLE_STDCALL(D3DDevice_SetViewport, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t v = a[0];
    // null keeps the stored viewport, as the library does
    if (v) g_state.viewport = {R32(v), R32(v + 4), R32(v + 8), R32(v + 12), GF(v + 16), GF(v + 20)};
    g_state.scissor_count = 0;
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_SetScissors, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_state.scissor_count = std::min<uint32_t>(a[0], 8);
    for (uint32_t i = 0; i < g_state.scissor_count * 4; i++) g_state.scissors[i] = R32(a[2] + i * 4);
    return 0;
}

HLE_STDCALL(D3DDevice_SetScreenSpaceOffset, 2) {
    g_state.ss_offset_x = ArgF(a, 0);
    g_state.ss_offset_y = ArgF(a, 1);
    UpdateViewportConstants();
    return 0;
}

// render states

HLE_FASTCALL(D3DDevice_SetRenderState_Simple, 0) {
    uint32_t method = a[0] & 0x1FFC, value = a[1];
    SetSimple(method, value);
    return 0;
}

HLE_STDCALL(D3DDevice_SetRenderStateNotInline, 2) {
    uint32_t rs = a[0], v = a[1];
    if (rs < gpu::kRsDeferredFirst) {
        uint32_t method = R32(kSimpleEncode + rs * 4) & 0x1FFC;
        SetSimple(method, v);
        W32(kRenderState + rs * 4, v);  // titles read their states back from the library's table
    } else if (rs < gpu::kRsMax) {
        SetComplex(rs, v);
    }
    return 0;
}

#define COMPLEX_STATE(name, rs)                       \
    HLE_STDCALL(D3DDevice_SetRenderState_##name, 1) { \
        SetComplex(rs, a[0]);                         \
        return 0;                                     \
    }
COMPLEX_STATE(PSTextureModes, gpu::kRsPsTextureModes)
COMPLEX_STATE(VertexBlend, gpu::kRsVertexBlend)
COMPLEX_STATE(FogColor, gpu::kRsFogColor)
COMPLEX_STATE(FillMode, gpu::kRsFillMode)
COMPLEX_STATE(BackFillMode, gpu::kRsBackFillMode)
COMPLEX_STATE(TwoSidedLighting, gpu::kRsTwoSidedLighting)
COMPLEX_STATE(NormalizeNormals, gpu::kRsNormalizeNormals)
COMPLEX_STATE(ZEnable, gpu::kRsZEnable)
COMPLEX_STATE(StencilEnable, gpu::kRsStencilEnable)
COMPLEX_STATE(StencilFail, gpu::kRsStencilFail)
COMPLEX_STATE(FrontFace, gpu::kRsFrontFace)
COMPLEX_STATE(CullMode, gpu::kRsCullMode)
COMPLEX_STATE(TextureFactor, gpu::kRsTextureFactor)
COMPLEX_STATE(LogicOp, gpu::kRsLogicOp)
COMPLEX_STATE(EdgeAntiAlias, gpu::kRsEdgeAntiAlias)
COMPLEX_STATE(MultiSampleAntiAlias, gpu::kRsMultiSampleAntiAlias)
COMPLEX_STATE(MultiSampleMask, gpu::kRsMultiSampleMask)
COMPLEX_STATE(MultiSampleMode, gpu::kRsMultiSampleMode)
COMPLEX_STATE(MultiSampleRenderTargetMode, gpu::kRsMultiSampleRenderTargetMode)
COMPLEX_STATE(ShadowFunc, gpu::kRsShadowFunc)
COMPLEX_STATE(LineWidth, gpu::kRsLineWidth)
COMPLEX_STATE(SampleAlpha, gpu::kRsSampleAlpha)
COMPLEX_STATE(Dxt1NoiseEnable, gpu::kRsDxt1NoiseEnable)
COMPLEX_STATE(YuvEnable, gpu::kRsYuvEnable)
COMPLEX_STATE(OcclusionCullEnable, gpu::kRsOcclusionCullEnable)
COMPLEX_STATE(StencilCullEnable, gpu::kRsStencilCullEnable)
COMPLEX_STATE(RopZCmpAlwaysRead, gpu::kRsRopZCmpAlwaysRead)
COMPLEX_STATE(RopZRead, gpu::kRsRopZRead)
COMPLEX_STATE(DoNotCullUncompressed, gpu::kRsDoNotCullUncompressed)

HLE_STDCALL(D3DDevice_SetTextureState_TexCoordIndex, 2) {
    g_state.tss[a[0] & 3][gpu::kTssTexCoordIndex] = a[1];
    W32(kTextureState + ((a[0] & 3) * kStageStates + gpu::kTssTexCoordIndex) * 4, a[1]);
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BumpEnv, 3) {
    if (a[1] >= gpu::kTssBumpEnvMat00 && a[1] <= gpu::kTssBumpEnvLOffset) g_state.tss[a[0] & 3][a[1]] = a[2];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_BorderColor, 2) {
    g_state.tss[a[0] & 3][gpu::kTssBorderColor] = a[1];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureState_ColorKeyColor, 2) {
    g_state.tss[a[0] & 3][gpu::kTssColorKeyColor] = a[1];
    return 0;
}
HLE_STDCALL(D3DDevice_SetTextureStageStateNotInline, 3) {
    uint32_t stage = a[0] & 3, type = a[1], v = a[2];
    if (type < gpu::kTssCount) {
        g_state.tss[stage][type] = v;
        W32(kTextureState + (stage * kStageStates + type) * 4, v);
    }
    return 0;
}

// the XDK's transform types: view 0, projection 1, texture 2-5, world 6-9; the renderer keeps Direct3D 8's numbers
// (view 2, projection 3, texture 16, world 256). The device copy is what GetTransform reads.
HLE_STDCALL(D3DDevice_SetTransform, 2) {
    uint32_t t = a[0];
    if (t >= 10) return 0;
    std::memcpy(HostPtr(kDevice + kDevTransforms + t * 64), HostPtr(a[1]), 64);
    uint32_t pc = t < 2 ? t + 2 : t < 6 ? t + 14 : t + 250;
    std::memcpy(g_state.transforms[pc].data(), HostPtr(a[1]), 64);
    return 0;
}

HLE_STDCALL(D3DDevice_SetMaterial, 1) {
    std::memcpy(g_state.material.data(), HostPtr(a[0]), 17 * 4);
    return 0;
}

// the XDK keeps its own light lists, the renderer gets a copy
HLE_WRAP(D3DDevice_SetLight, 2) {
    uint32_t i = a[0], l = a[1];
    if (i < 8 && l) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        std::memcpy(g_state.lights[i].data(), HostPtr(l), 26 * 4);
    }
}
HLE_WRAP(D3DDevice_LightEnable, 2) {
    uint32_t i = a[0], on = a[1];
    if (i < 8) {
        std::lock_guard<std::recursive_mutex> lock(g_lock);
        g_state.light_enable = on ? g_state.light_enable | 1u << i : g_state.light_enable & ~(1u << i);
    }
}

// resources in use

HLE_STDCALL(D3DDevice_SetTexture, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t stage = a[0] & 3, tex = a[1];
    uint32_t old = Dev(kDevTextures + stage * 4);
    // bound again: the AddRef and Release would cancel out
    bool same = tex == old;
    if (!same) AddRef(ctx, tex);
    SetDev(kDevTextures + stage * 4, tex);
    if (!same) Release(ctx, old);
    g_state.textures[stage] = tex;
    W32(kDirtyFlags, R32(kDirtyFlags) | XDK_DirtyFlags_Texture);
    return 0;
}

// SetPalette(stage, palette): the colours a P8 texture of the stage looks up
HLE_STDCALL(D3DDevice_SetPalette, 2) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Palettes));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t stage = a[0] & 3, pal = a[1];
    uint32_t old = Dev(kDevPalettes + stage * 4);
    AddRef(ctx, pal);
    SetDev(kDevPalettes + stage * 4, pal);
    Release(ctx, old);
    g_state.palettes[stage] = pal;
    return 0;
}

// SwitchTexture(method, data, format), fastcall: a swizzled texture of the bound one's shape replaces it. It is
// bound through a header of the stage's own holding the bound texture's fields with the new data and format.
HLE_FASTCALL(D3DDevice_SwitchTexture, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    static uint32_t headers[4];
    // texture methods from 0x1B00, 0x40 per stage
    uint32_t stage = (((a[0] & 0x1FFC) - 0x1B00) >> 6) & 3, cur = g_state.textures[stage];
    uint32_t& h = headers[stage];
    if (!h) h = mem::AllocSystem(20);
    if (cur && cur != h) std::memcpy(HostPtr(h), HostPtr(cur), 20);
    W32(h + 4, a[1]);
    W32(h + 12, a[2]);
    g_state.textures[stage] = h;
    return 0;
}

HLE_STDCALL(D3DDevice_SetStreamSource, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t n = a[0] & 15, vb = a[1], stride = a[2];
    uint32_t old = R32(kStreams + n * kStreamSize + XDK_Stream_Buffer);
    bool same = vb == old;
    if (!same) AddRef(ctx, vb);
    W32(kStreams + n * kStreamSize + XDK_Stream_Stride, stride);
    W32(kStreams + n * kStreamSize + XDK_Stream_Buffer, vb);
    if (!same) Release(ctx, old);
    g_state.streams[n] = {vb, stride};
    return 0;
}

HLE_STDCALL(D3DDevice_SetIndices, 2) {
    XDK_REQUIRE("d3d", XDK_DATA(D3D_IndexData));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t ib = a[0];
    uint32_t old = Dev(kDevIndexBuffer);
    bool same = ib == old;
    if (!same) AddRef(ctx, ib);
    W32(kIndexData, ib ? R32(ib + 4) : 0);
    SetDev(kDevIndexBuffer, ib);
    SetDev(kDevBaseVertex, a[1]);
    if (!same) Release(ctx, old);
    g_state.index_buffer = ib;
    g_state.index_data = ib ? R32(ib + 4) : 0;
    g_state.base_vertex = a[1];
    return 0;
}

// shaders

HLE_STDCALL(D3DDevice_CreateVertexShader, 4) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t decl = a[0], func = a[1], out = a[2];
    auto vs = std::make_shared<gpu::VertexShader>();
    if (decl) {
        for (uint32_t i = 0; i < 1024; i++) {
            uint32_t t = R32(decl + i * 4);
            vs->decl.push_back(t);
            if (t == 0xFFFFFFFF) break;
        }
    }
    if (func) {
        uint32_t hdr = R32(func);
        vs->program_type = hdr & 0xFFFF;
        uint32_t n = hdr >> 16;
        for (uint32_t i = 0; i < n * 4; i++) vs->program.push_back(R32(func + 4 + i * 4));
    }
    gpu::ParseDeclaration(*vs);
    uint32_t rec = mem::AllocSystem(16, 16);
    vs->handle = rec | 1;
    g_vs[vs->handle] = vs;
    W32(out, vs->handle);
    LOG_FIRST(64, "d3d: vertex shader %08X, %zu decl tokens, %zu instructions, type %X", vs->handle, vs->decl.size(),
              vs->program.size() / 4, vs->program_type);
    return 0;
}

HLE_STDCALL(D3DDevice_DeleteVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    if (it != g_vs.end()) {
        mem::FreeSystem(a[0] & ~1u);
        g_vs.erase(it);
    }
    return 0;
}

// (handle, data, size in and out): the program as it was given, the size alone without data or room
HLE_STDCALL(D3DDevice_GetVertexShaderFunction, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    uint32_t words = it == g_vs.end() ? 0 : uint32_t(it->second->program.size());
    uint32_t need = words ? 4 + words * 4 : 0, room = R32(a[2]);
    W32(a[2], need);
    if (need > room) return a[1] ? 0x88760867 : 0;  // D3DERR_MOREDATA
    if (!a[1] || !need) return 0;
    W32(a[1], it->second->program_type | words / 4 << 16);
    for (uint32_t i = 0; i < words; i++) W32(a[1] + 4 + i * 4, it->second->program[i]);
    return 0;
}

// the program memory slot the bound shader was selected at (SelectVertexShader), -1 when it was bound otherwise
static int g_vs_selected_slot = -1;

HLE_STDCALL(D3DDevice_SetVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_vs_selected_slot = -1;
    uint32_t h = a[0];
    g_state.vs_handle = h;
    g_state.vs = nullptr;
    if (gpu::IsShaderHandle(h)) {
        auto it = g_vs.find(h);
        if (it != g_vs.end()) {
            g_state.vs = it->second;
            // constants declared with the shader load when it is selected
            for (auto& [reg, v] : it->second->constants)
                if (reg < 192) g_state.vsc[reg] = v;
        } else {
            LOG_FIRST(8, "d3d: SetVertexShader with unknown handle %08X", h);
        }
    }
    return 0;
}

// XBE_WATCH_CONST=<hardware register>: who writes it (the first 24 distinct callers and values), to find which code
// owns a constant an effect reads wrong
static void NoteConstantWrite(X86Context& ctx, const char* via, uint32_t reg, uint32_t count, uint32_t src) {
    static const int watch = [] {
        const char* v = std::getenv("XBE_WATCH_CONST");
        return v ? int(std::strtol(v, nullptr, 0)) : -1;
    }();
    if (watch < 0 || int(reg) > watch || int(reg + count) <= watch) return;
    static std::set<uint64_t> told;
    uint32_t ret = R32(ctx.esp);
    float v[4];
    std::memcpy(v, HostPtr(src + (uint32_t(watch) - reg) * 16), 16);
    uint64_t key = uint64_t(ret) << 32 | uint32_t(int(v[0] * 1000) * 31 + int(v[2] * 1000));
    if (told.size() < 24 && told.insert(key).second)
        LOGR("constant c%d (hw %d) written by %s from %08X: (%g %g %g %g)", watch - 96, watch, via, ret, v[0], v[1], v[2], v[3]);
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant1Fast, 0) {
    NoteConstantWrite(ctx, "1Fast", a[0], 1, a[1]);
    uint32_t reg = a[0];
    if (reg < 192) std::memcpy(g_state.vsc[reg].data(), HostPtr(a[1]), 16);
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant1, 0) {
    NoteConstantWrite(ctx, "1", a[0], 1, a[1]);
    uint32_t reg = a[0];
    if (reg < 192) std::memcpy(g_state.vsc[reg].data(), HostPtr(a[1]), 16);
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstant4, 0) {
    NoteConstantWrite(ctx, "4", a[0], 4, a[1]);
    uint32_t reg = a[0], src = a[1];
    for (uint32_t i = 0; i < 4 && reg + i < 192; i++) std::memcpy(g_state.vsc[reg + i].data(), HostPtr(src + i * 16), 16);
    return 0;
}

HLE_FASTCALL(D3DDevice_SetVertexShaderConstantNotInlineFast, 1) {
    NoteConstantWrite(ctx, "NotInlineFast", a[0], a[2] / 4, a[1]);
    uint32_t reg = a[0], src = a[1], dwords = a[2];
    for (uint32_t i = 0; i < dwords / 4 && reg + i < 192; i++) std::memcpy(g_state.vsc[reg + i].data(), HostPtr(src + i * 16), 16);
    return 0;
}

// Vertex program memory: Load writes instructions at a slot, Select runs the program that starts at one
namespace {
constexpr uint32_t kProgramSlots = 136;
constexpr uint32_t kInstructionDwords = 4;
constexpr uint32_t kLastInstruction = 1;  // bit 0 of an instruction's fourth dword
constexpr uint32_t kVertexProgramType = 0x2078;
constexpr uint32_t kInputRegisters = 16;

// guest vertex shader object, the record a handle points at
constexpr uint32_t kShaderInputs = 0x14;  // 16 inputs of {stream, offset, D3DVSDT type, unused}
constexpr uint32_t kShaderInputBytes = 16;
constexpr uint32_t kTypeNone = 0x02;  // D3DVSDT_NONE

std::array<uint32_t, kProgramSlots * kInstructionDwords> g_program_memory{};
std::map<uint64_t, std::shared_ptr<gpu::VertexShader>> g_selected;  // kept alive, the render thread keys by pointer

// bytes of one D3DVSDT element: kind in the low nibble, count in the next
uint32_t ElementBytes(uint32_t type) {
    uint32_t kind = type & 15;
    uint32_t count = (type >> 4) & 15;
    if (kind == 0 || kind == 6) return 4;          // D3DCOLOR, packed 11:11:10
    if (kind == 1 || kind == 5) return 2 * count;  // shorts
    if (kind == 4) return count;                   // bytes
    return 4 * count;                              // floats
}

void StoreProgram(uint32_t slot, const std::vector<uint32_t>& words) {
    if (slot >= kProgramSlots) return;
    size_t room = g_program_memory.size() - slot * kInstructionDwords;
    std::copy_n(words.begin(), std::min(words.size(), room), g_program_memory.begin() + slot * kInstructionDwords);
}

// a {type | count << 16, instructions} function's instructions
std::vector<uint32_t> FunctionWords(uint32_t function) {
    uint32_t count = R32(function) >> 16;
    std::vector<uint32_t> words(count * kInstructionDwords);
    for (uint32_t i = 0; i < words.size(); i++) words[i] = R32(function + 4 + i * 4);
    return words;
}

// the instructions from slot to the last one
std::vector<uint32_t> ProgramAt(uint32_t slot) {
    std::vector<uint32_t> program;
    for (; slot < kProgramSlots; slot++) {
        const uint32_t* insn = &g_program_memory[slot * kInstructionDwords];
        program.insert(program.end(), insn, insn + kInstructionDwords);
        if (insn[3] & kLastInstruction) break;
    }
    return program;
}

// a guest made shader's inputs, as its object holds them
void ApplyGuestInputs(uint32_t handle, gpu::VertexShader& vs) {
    uint32_t inputs = (handle & ~1u) + kShaderInputs;
    for (uint32_t reg = 0; reg < kInputRegisters; reg++) {
        uint32_t entry = inputs + reg * kShaderInputBytes;
        uint32_t stream = R32(entry);
        uint32_t offset = R32(entry + 4);
        uint32_t type = R32(entry + 8);
        if (type == kTypeNone || stream >= vs.stream_stride.size()) continue;
        vs.inputs[reg] = {int(stream), offset, type};
        uint32_t end = offset + ElementBytes(type);
        vs.stream_stride[stream] = std::max(vs.stream_stride[stream], end);
    }
}

// the vertex inputs a selected program reads: a host made shader's, else the guest object's
void ApplyShaderInputs(uint32_t handle, gpu::VertexShader& vs) {
    auto it = g_vs.find(handle);
    if (it == g_vs.end()) {
        ApplyGuestInputs(handle, vs);
        return;
    }
    vs.inputs = it->second->inputs;
    vs.stream_stride = it->second->stream_stride;
}

// one shader object per program and input layout; handle 0 keeps the bound shader's inputs
std::shared_ptr<gpu::VertexShader> SelectedShader(uint32_t handle, uint32_t slot) {
    gpu::VertexShader vs;
    vs.program = ProgramAt(slot);
    vs.program_type = kVertexProgramType;
    if (handle) {
        ApplyShaderInputs(handle, vs);
    } else {
        vs.inputs = g_state.vs->inputs;
        vs.stream_stride = g_state.vs->stream_stride;
    }
    uint64_t key = gpu::Hash(vs.program.data(), vs.program.size() * 4);
    key = gpu::Hash(vs.inputs.data(), sizeof(vs.inputs), key);
    key = gpu::Hash(vs.stream_stride.data(), sizeof(vs.stream_stride), key);
    auto& kept = g_selected[key];
    if (!kept) kept = std::make_shared<gpu::VertexShader>(std::move(vs));
    return kept;
}

// A program loaded over the one the bound shader runs: the console runs program memory from the selected start,
// so the new program takes effect without another Select. Ghost Recon 2 selects slot 12 once (SelectVertexShaderDirect)
// and loads each effect's program there (0x333F0): its menu text kept the 2D program, positions collapsed, no text.
void ReselectAfterLoad(uint32_t slot, uint32_t count) {
    int at = g_vs_selected_slot;
    if (at < 0 || !g_state.vs || uint32_t(at) < slot || uint32_t(at) >= slot + std::max(count, 1u)) return;
    g_state.vs = SelectedShader(gpu::IsShaderHandle(g_state.vs_handle) ? g_state.vs_handle : 0, uint32_t(at));
}
}  // namespace

// (handle, slot): the program a shader was made with, stored at the slot
HLE_STDCALL(D3DDevice_LoadVertexShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto it = g_vs.find(a[0]);
    if (it == g_vs.end()) {
        LOG_FIRST(8, "d3d: LoadVertexShader with unknown handle %08X", a[0]);
        return 0;
    }
    StoreProgram(a[1], it->second->program);
    ReselectAfterLoad(a[1], uint32_t(it->second->program.size() / kInstructionDwords));
    return 0;
}

// (function, slot)
HLE_STDCALL(D3DDevice_LoadVertexShaderProgram, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    std::vector<uint32_t> words = FunctionWords(a[0]);
    StoreProgram(a[1], words);
    ReselectAfterLoad(a[1], uint32_t(words.size() / kInstructionDwords));
    return 0;
}

// (handle, slot): the program at the slot runs with the handle's inputs; handle 0 only moves the start
HLE_STDCALL(D3DDevice_SelectVertexShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t handle = a[0];
    bool program_bound = gpu::IsShaderHandle(g_state.vs_handle) && g_state.vs;
    if (!handle && !program_bound) {
        LOG_FIRST(8, "d3d: SelectVertexShader at slot %u without a bound vertex shader", a[1]);
        return 0;
    }
    g_state.vs = SelectedShader(handle, a[1]);
    if (handle) g_state.vs_handle = handle;
    g_vs_selected_slot = int(a[1]);  // a later load over this slot changes the running program (ReselectAfterLoad)
    return 0;
}

// (handle, stream count, D3DSTREAM_INPUT {vertex buffer, stride, offset}[]): the bound program reads its vertices
// from these streams through the handle's input layout, instead of SetStreamSource's; handle 0 goes back to those.
// SetVertexShaderInputDirect fills the device's direct record (0x43C738 in Ghost Recon 2) with the layout first, then
// calls this. Without it the title's streams never reached the renderer and every world draw was dropped (no inputs;
// Ghost Recon 2 in game: only the sky, HUD and post effects drawn, 2026-11-19).
HLE_STDCALL(D3DDevice_SetVertexShaderInput, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t handle = a[0], count = std::min<uint32_t>(a[1], 16), list = a[2];
    if (!handle) {
        for (uint32_t n = 0; n < 16; n++)
            g_state.streams[n] = {R32(kStreams + n * kStreamSize + XDK_Stream_Buffer),
                                  R32(kStreams + n * kStreamSize + XDK_Stream_Stride)};
        return 0;
    }
    uint32_t offsets[16] = {};
    for (uint32_t n = 0; n < count; n++) {
        uint32_t e = list + n * 12;
        g_state.streams[n] = {R32(e), R32(e + 4)};
        offsets[n] = R32(e + 8);
    }
    for (uint32_t n = count; n < 16; n++) g_state.streams[n] = {};
    gpu::VertexShader vs;
    if (g_state.vs) {
        vs.program = g_state.vs->program;
        vs.program_type = g_state.vs->program_type;
    }
    ApplyGuestInputs(handle, vs);
    for (auto& in : vs.inputs)
        if (in.stream >= 0 && uint32_t(in.stream) < 16) in.offset += offsets[in.stream];
    uint64_t key = gpu::Hash(vs.program.data(), vs.program.size() * 4);
    key = gpu::Hash(vs.inputs.data(), sizeof(vs.inputs), key);
    key = gpu::Hash(vs.stream_stride.data(), sizeof(vs.stream_stride), key);
    auto& kept = g_selected[key];
    if (!kept) kept = std::make_shared<gpu::VertexShader>(std::move(vs));
    g_state.vs = kept;
    g_state.vs_handle = handle;
    return 0;
}
HLE_STDCALL(D3DDevice_SetShaderConstantMode, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_own_constants = a[0] & 0x10;  // D3DSCM_NORESERVEDCONSTANTS
    UpdateViewportConstants();
    return 0;
}

HLE_STDCALL(D3DDevice_CreatePixelShader, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    auto ps = std::make_shared<gpu::PixelShader>();
    std::memcpy(ps->def, HostPtr(a[0]), sizeof(ps->def));
    uint32_t rec = mem::AllocSystem(16, 16);
    ps->handle = rec;
    g_ps[rec] = ps;
    W32(a[1], rec);
    return 0;
}

HLE_STDCALL(D3DDevice_DeletePixelShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (g_ps.erase(a[0])) mem::FreeSystem(a[0]);
    return 0;
}

HLE_STDCALL(D3DDevice_SetPixelShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_state.ps = nullptr;
    if (!a[0]) return 0;
    auto it = g_ps.find(a[0]);
    if (it != g_ps.end()) {
        g_state.ps = it->second;
    } else if (XDK_PixelShader_Definition != xdk::kUnknown) {
        // made by library code the title inlined: the object points at its definition, handles are reused
        static std::unordered_map<uint32_t, std::shared_ptr<gpu::PixelShader>> made;
        const void* def = HostPtr(R32(a[0] + XDK_PixelShader_Definition));
        auto& ps = made[a[0]];
        if (!ps || std::memcmp(ps->def, def, sizeof(ps->def))) {
            ps = std::make_shared<gpu::PixelShader>();
            ps->handle = a[0];
            std::memcpy(ps->def, def, sizeof(ps->def));
        }
        g_state.ps = ps;
    } else {
        LOG_FIRST(8, "d3d: SetPixelShader with unknown handle %08X", a[0]);
        return 0;
    }
    // the definition loads the combiner state like the XDK pushes it
    const uint32_t* d = g_state.ps->def;
    {  // each shader once: who sets it, made here or by the library, its definition (D3DPIXELSHADERDEF, 60 dwords)
        static std::set<uint64_t> told;  // by definition: a title reuses one handle for many (SetPixelShaderProgram)
        uint64_t key = 1469598103934665603ull;
        for (int i = 0; i < 60; i++) key = (key ^ d[i]) * 1099511628211ull;
        if (told.size() < 24 && told.insert(key).second) {
            std::string s;
            for (int i = 0; i < 60; i++) {
                char b[12];
                std::snprintf(b, sizeof b, "%s%08X", i % 8 ? " " : " |", d[i]);
                s += b;
            }
            LOGI("d3d: pixel shader %08X (%s) set from %08X, def%s", a[0], g_ps.count(a[0]) ? "made here" : "library",
                 R32(ctx.esp), s.c_str());
        }
    }
    for (int i = 0; i < 8; i++) {
        SetSimple(gpu::kMPsAlphaInputs + i * 4, d[0 + i]);
        SetSimple(gpu::kMPsConstant0 + i * 4, d[10 + i]);
        SetSimple(gpu::kMPsConstant1 + i * 4, d[18 + i]);
        SetSimple(gpu::kMPsAlphaOutputs + i * 4, d[26 + i]);
        SetSimple(gpu::kMPsRgbInputs + i * 4, d[34 + i]);
        SetSimple(gpu::kMPsRgbOutputs + i * 4, d[45 + i]);
    }
    SetSimple(gpu::kMPsFinalAbcd, d[8]);
    SetSimple(gpu::kMPsFinalEfgh, d[9]);
    SetSimple(gpu::kMPsCompareMode, d[42]);
    SetSimple(gpu::kMPsFinalConstant0, d[43]);
    SetSimple(gpu::kMPsFinalConstant1, d[44]);
    SetSimple(gpu::kMPsCombinerCount, d[53]);
    SetSimple(gpu::kMPsDotMapping, d[55]);
    SetSimple(gpu::kMPsInputTexture, d[56]);
    SetComplex(gpu::kRsPsTextureModes, d[54]);
    return 0;
}

// (out): the bound shaders as the runtime has them. The library's versions read the device's own fields, which the
// runtime does not keep: UIX saves and restores the state around its drawing with these, and restored a stale
// internal pointer as the pixel shader, so every later 2D draw was shaded with garbage (Ghost Recon 2's menu text
// and pieces invisible; 2026-11-19). Not found by signature: set by hand in the config.
HLE_STDCALL(D3DDevice_GetVertexShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (a[0]) W32(a[0], g_state.vs_handle);
    return 0;
}
HLE_STDCALL(D3DDevice_GetPixelShader, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    if (a[0]) W32(a[0], g_state.ps ? g_state.ps->handle : 0);
    return 0;
}

HLE_STDCALL(D3DDevice_SetPixelShaderConstant, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t reg = a[0], src = a[1], n = a[2];
    for (uint32_t i = 0; i < n && reg + i < 16; i++) std::memcpy(g_state.psc[reg + i].data(), HostPtr(src + i * 16), 16);
    gpu::ApplyPixelConstants(g_state, reg, n);
    gpu::MarkAllSimple();  // it writes the combiner constants into simple
    return 0;
}

// drawing

HLE_STDCALL(D3DDevice_DrawVertices, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    DrawCtx draw_ctx(ctx);  // F9: the game's stack at a kind's first draw
    Walk(Dev(kDevPush));  // a visibility test begun since the last draw counts this one
    SyncDeferred();
    g_draws++;
    BeforeDraw(false);
    ReportScreenBox(a[1], a[2], nullptr);
    if (g_backend) g_backend->Draw(g_state, a[0], a[1], a[2], nullptr);
    Extra2d(a[0], a[1], a[2]);  // the game's own triangles added (GameInfo::extra_2d)
    MaskAlso(a[0], a[1], a[2], nullptr);  // smoke drawn in place into the smoke mask too
    return 0;
}

HLE_STDCALL(D3DDevice_DrawIndexedVertices, 3) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    DrawCtx draw_ctx(ctx);  // F9: the game's stack at a kind's first draw
    Walk(Dev(kDevPush));
    SyncDeferred();
    const uint8_t* indices = a[2] ? static_cast<const uint8_t*>(HostPtr(a[2])) : nullptr;
    g_draws++;
    BeforeDraw(false);
    ReportScreenBox(0, a[1], reinterpret_cast<const uint16_t*>(indices));
    if (g_backend) g_backend->Draw(g_state, a[0], 0, a[1], indices);
    MaskAlso(a[0], 0, a[1], indices);
    return 0;
}

// DrawVerticesUP(prim, count, vertices, stride): the vertices are copied to a ring the render thread reads, stream 0
// points there through a vertex buffer header for the draw. A half of the ring is written again once the draws
// that read it are done.
namespace {
constexpr uint32_t kUpRing = 4u << 20, kUpHalf = kUpRing / 2;
uint32_t g_up_ring = 0, g_up_pos = 0, g_up_header = 0, g_up_fence[2] = {};

uint32_t UpVertices(const void* src, uint32_t bytes) {
    if (!g_up_ring) {
        g_up_ring = mem::AllocContiguous(kUpRing, 0, 0xFFFFFFFF, 0x1000);
        g_up_header = mem::AllocSystem(20);
        std::memset(HostPtr(g_up_header), 0, 20);
        W32(g_up_header, 1);  // a vertex buffer, one reference
    }
    bytes = std::min(bytes, kUpHalf);
    uint32_t room = (bytes + 63) & ~63u;
    // a draw is kept within one half: straddling two, the half it began in was fenced before it, and the next turn
    // round wrote over its vertices while the GPU had yet to read them (Ghost Recon 2's native grass, draws of up to
    // 1.6 MB, streaks in the sky at Grass Distance above 6x; user, 2026-11-27)
    uint32_t pos = g_up_pos >= kUpRing ? 0 : g_up_pos, half_end = (pos / kUpHalf + 1) * kUpHalf;
    if (pos + room > half_end) pos = half_end % kUpRing;
    uint32_t from = g_up_pos ? (g_up_pos - 1) / kUpHalf : 1, to = pos / kUpHalf;
    if (to != from) {
        g_up_fence[from] = g_backend->Fence();
        g_backend->WaitFence(g_up_fence[to]);
    }
    std::memcpy(HostPtr(g_up_ring + pos), src, bytes);
    g_up_pos = pos + room;
    W32(g_up_header + 4, mem::PhysicalFromVirtual(g_up_ring + pos));
    return g_up_header;
}

void DrawUp(uint32_t prim, uint32_t count, const void* vertices, uint32_t stride, const uint16_t* indices = nullptr) {
    if (!g_backend || !count || !stride) return;
    SyncDeferred();
    // indexed: count is of indices, the ring takes the vertices up to the highest one
    uint32_t used = indices ? *std::max_element(indices, indices + count) + 1u : count;
    auto stream = g_state.streams[0];
    g_draws++;
    // before this draw's vertices go up: the held particles BeforeDraw may draw put theirs in the same ring header,
    // and this draw then took the last one's (the objective star drawn as a smoke puff's shape; user, 2026-11-13)
    BeforeDraw(true);
    if (g_tracing && g_trace_lines <= 200) {  // F9 detail: the draw's first vertices (as floats) and its shape
        const float* f = static_cast<const float*>(vertices);
        uint32_t n = std::min<uint32_t>(stride / 4, 12);
        std::string s;
        for (uint32_t v = 0; v < std::min<uint32_t>(used, 4); v++) {
            s += " |";
            for (uint32_t k = 0; k < n; k++) {
                char b[24];
                std::snprintf(b, sizeof b, " %g", f[v * stride / 4 + k]);
                s += b;
            }
        }
        // and the first texture's data: how many of its first 4 KB are not zero, and the first bytes
        uint32_t t0 = g_state.textures[0], nonzero = 0, first = 0;
        if (t0 && R32(t0 + 4)) {
            uint32_t data = mem::VirtualFromPhysical(R32(t0 + 4));
            for (uint32_t i = 0; i < 4096; i += 4) nonzero += (R32(data + i) != 0) * 4;
            first = R32(data);
        }
        LOGR("draw trace:   prim %u count %u stride %u%s | tex data %u/4096 nonzero, first %08X", prim, count, stride, s.c_str(),
             nonzero, first);
    }
    g_state.streams[0] = {UpVertices(vertices, used * stride), stride};
    ReportScreenBox(0, count, indices);
    if (HoldsParticle()) {  // smoke or dust over the world: drawn after the occlusion (ReleaseParticles)
        if (g_held_n == g_held.size()) g_held.push_back(std::make_unique<HeldDraw>());
        HeldDraw& h = *g_held[g_held_n++];
        h.state = g_state;
        h.prim = prim;
        h.count = count;
        h.stride = stride;
        h.vertices.assign(static_cast<const uint8_t*>(vertices), static_cast<const uint8_t*>(vertices) + used * stride);
        if (indices) h.indices.assign(indices, indices + count);
        else h.indices.clear();
        for (int t = 0; t < 4; t++)
            for (int k = 0; k < 5; k++) h.tex[t][k] = g_state.textures[t] ? R32(g_state.textures[t] + 4 * k) : 0;
        g_state.streams[0] = stream;
        return;
    }
    g_backend->Draw(g_state, prim, 0, count, reinterpret_cast<const uint8_t*>(indices));
    g_state.streams[0] = stream;
}

// GameInfo::extra_2d: a 2D triangle list from a vertex buffer, and the game's own triangles drawn straight after it
void Extra2d(uint32_t prim, uint32_t start, uint32_t count) {
    if (!app::kGame.extra_2d || prim != 5 || !count || count > 256 || !g_backend) return;
    const auto& s = g_state.streams[0];
    if (!s.vb || s.stride < 12 || s.stride > 64) return;
    const auto& proj = g_state.transforms[3];  // fixed function under an orthographic projection
    if ((g_state.vs && !g_state.vs->program.empty()) || proj[3] != 0 || proj[7] != 0 || proj[11] != 0 || proj[15] != 1)
        return;
    uint32_t data = mem::VirtualFromPhysical(R32(s.vb + 4));
    if (!data) return;
    static uint8_t out[64 * 64];
    uint32_t n = app::kGame.extra_2d(static_cast<const uint8_t*>(HostPtr(data + start * s.stride)), count, s.stride, out,
                                     sizeof out / s.stride);
    if (n) DrawUp(prim, n, out, s.stride);
}

// bytes per vertex of the bound format: stream 0 of the FVF or of the shader's declaration
uint32_t VertexBytes() {
    if (gpu::IsShaderHandle(g_state.vs_handle)) return g_state.vs ? g_state.vs->stream_stride[0] : 0;
    gpu::VertexShader fvf;
    gpu::FvfInputs(g_state.vs_handle, fvf);
    return fvf.stream_stride[0];
}

uint32_t g_push_begin = 0;
}  // namespace

// Begin/End immediate mode. Titles inline Begin and the vertex data calls, so their commands are read from the scratch buffer.
namespace d3d {
namespace {
uint32_t g_im_prim = 0, g_im_mask = 0;  // open primitive, slots it wrote
float g_im_attr[64];                    // 16 slots of x y z w
std::vector<float> g_im_vertices;       // every slot per vertex

// visibility tests: depth passing pixels are counted while enabled, a report gets the count since the clear,
// at a physical address in the first 16 MB
void ApplyVisibilityMethod(uint32_t m, uint32_t v) {
    constexpr uint32_t kReportAddressMask = 0xFFFFFF;
    if (m == gpu::kMCountEnable) SetSimple(gpu::kMCountEnable, v);
    if (!g_backend) return;
    if (m == gpu::kMClearReport) g_backend->ClearReport();
    if (m == gpu::kMGetReport) g_backend->GetReport(mem::VirtualFromPhysical(v & kReportAddressMask));
}

// draws the open primitive: the slots it wrote are FLOAT4 inputs of the bound program, or of the fixed pipeline
void EndPrimitive() {
    struct Made {
        std::shared_ptr<gpu::VertexShader> from, vs;
    };
    // the render thread tells shaders apart by pointer: one object per program and slot set, the program kept alive
    static std::map<std::pair<gpu::VertexShader*, uint32_t>, Made> made;
    static std::vector<float> packed;
    uint32_t prim = g_im_prim, count = uint32_t(g_im_vertices.size() / 64), handle = g_state.vs_handle;
    g_im_prim = 0;
    if (!prim || !count) return;
    // under an FVF the slots feed the fixed pipeline; XYZRHW keeps them in screen space
    bool program = gpu::IsShaderHandle(handle);
    bool rhw = !program && (handle & 0xE) == 4;
    auto bound = g_state.vs, from = program ? bound : nullptr;
    Made& m = made[{from.get(), g_im_mask}];
    if (!m.vs) {
        m.from = from;
        m.vs = std::make_shared<gpu::VertexShader>();
        if (from) {
            m.vs->program = from->program;
            m.vs->program_type = from->program_type;
        }
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) {
                m.vs->inputs[s] = {0, m.vs->stream_stride[0], 0x42};
                m.vs->stream_stride[0] += 16;
            }
    }
    packed.clear();
    for (uint32_t v = 0; v < count; v++)
        for (uint32_t s = 0; s < 16; s++)
            if (g_im_mask >> s & 1) packed.insert(packed.end(), &g_im_vertices[v * 64 + s * 4], &g_im_vertices[v * 64 + s * 4] + 4);
    constexpr uint32_t kImmediateLayout = 0xFFFFFFF1;  // a shader handle (odd, high): the slot layout in vs is used
    g_state.vs = m.vs;
    g_state.vs_handle = program ? handle : kImmediateLayout;
    g_state.im_pretransformed = rhw;
    DrawUp(prim, count, packed.data(), m.vs->stream_stride[0]);
    g_state.vs = bound;
    g_state.vs_handle = handle;
    g_state.im_pretransformed = false;
}

// a begin/end or vertex data method opens, feeds or draws the immediate primitive; false for any other method
bool ApplyImmediate(uint32_t m, uint32_t v) {
    float f;
    float* a = g_im_attr;
    bool last = true;  // the slot's last component
    std::memcpy(&f, &v, 4);
    if (m == 0x17FC) {  // begin/end, 0 ends
        if (v) {
            g_im_prim = v;
            g_im_mask = 0;
            g_im_vertices.clear();
        } else {
            EndPrimitive();
        }
        return true;
    } else if (m >= 0x1880 && m < 0x1900) {  // 2 floats, z = 0 and w = 1
        a += (m - 0x1880) / 8 * 4;
        last = (m - 0x1880) / 4 & 1;
        a[last] = f;
        a[2] = 0;
        a[3] = 1;
    } else if (m >= 0x1940 && m < 0x1980) {  // 4 bytes
        a += (m - 0x1940) / 4 * 4;
        for (int c = 0; c < 4; c++) a[c] = (v >> c * 8 & 0xFF) / 255.0f;
    } else if (m >= 0x1A00 && m < 0x1B00) {  // 4 floats
        a += (m - 0x1A00) / 16 * 4;
        last = ((m - 0x1A00) / 4 & 3) == 3;
        a[(m - 0x1A00) / 4 & 3] = f;
    } else if (m >= 0x1500 && m < 0x150C) {  // position, 3 floats and w = 1
        last = m == 0x1508;
        a[(m - 0x1500) / 4] = f;
        a[3] = 1;
    } else if (m >= 0x1518 && m < 0x1528) {  // position, 4 floats
        last = m == 0x1524;
        a[(m - 0x1518) / 4] = f;
    } else {
        return false;
    }
    if (!g_im_prim) return true;
    g_im_mask |= 1u << (a - g_im_attr) / 4;
    if (a == g_im_attr && last) g_im_vertices.insert(g_im_vertices.end(), g_im_attr, g_im_attr + 64);
    return true;
}

// Vertex constants a title pushes itself (007 does a skinned mesh's ambient and material colour so): a load
// register, then four dwords per register from it on
constexpr uint32_t kConstantLoad = 0x1EA4;
constexpr uint32_t kConstantData = 0x0B80;
constexpr uint32_t kConstantDataEnd = 0x0C00;
constexpr uint32_t kConstantRegisters = 192;
uint32_t g_constant_register = 0;
uint32_t g_constant_component = 0;

// a constant load or data method updates the vertex constants; false for any other method
bool ApplyConstant(uint32_t m, uint32_t v) {
    if (m == kConstantLoad) {
        g_constant_register = v;
        g_constant_component = 0;
        return true;
    }
    if (m < kConstantData || m >= kConstantDataEnd) return false;
    if (g_constant_register < kConstantRegisters) {
        std::memcpy(&g_state.vsc[g_constant_register][g_constant_component], &v, 4);
        static const int watch = [] {  // XBE_WATCH_CONST, as NoteConstantWrite: written by pushed commands
            const char* e = std::getenv("XBE_WATCH_CONST");
            return e ? int(std::strtol(e, nullptr, 0)) : -1;
        }();
        if (int(g_constant_register) == watch && g_constant_component == 3) {
            const auto& c = g_state.vsc[g_constant_register];
            static int told = 0;
            if (told++ < 24)
                LOGR("constant c%d (hw %d) written by pushed commands: (%g %g %g %g)", watch - 96, watch, c[0], c[1], c[2],
                     c[3]);
        }
    }
    if (++g_constant_component == 4) {
        g_constant_component = 0;
        g_constant_register++;
    }
    return true;
}

// reads the commands pushed since the last call: vertex data between a begin and an end is drawn, visibility tests
// are run, constants are stored, the rest is skipped
void Walk(uint32_t end) {
    if (!g_walk || end < g_walk || end > g_scratch_push + g_scratch_size) return;
    for (uint32_t p = g_walk; p + 4 <= end;) {
        // count in bits 18 to 28, bit 30 keeps the method for every value
        uint32_t head = R32(p), method = head & 0x1FFC, n = (head >> 18) & 0x7FF;
        p += 4;
        if ((head & 0xA0030003) || n * 4 > end - p) break;  // anything but a method header
        for (uint32_t i = 0; i < n; i++, p += 4) {
            uint32_t m = head & 0x40000000 ? method : method + i * 4;
            uint32_t v = R32(p);
            ApplyVisibilityMethod(m, v);
            if (!ApplyConstant(m, v)) ApplyImmediate(m, v);
        }
    }
    g_walk = end;
}
}  // namespace
}  // namespace d3d

HLE_STDCALL(D3DDevice_DrawVerticesUP, 4) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    DrawCtx draw_ctx(ctx);  // F9: the game's stack at a kind's first draw
    Walk(Dev(kDevPush));
    DrawUp(a[0], a[1], HostPtr(a[2]), a[3]);
    return 0;
}
// (prim, index count, 16 bit indices, vertices, stride)
HLE_STDCALL(D3DDevice_DrawIndexedVerticesUP, 5) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    DrawCtx draw_ctx(ctx);  // F9: the game's stack at a kind's first draw
    Walk(Dev(kDevPush));
    DrawUp(a[0], a[1], HostPtr(a[3]), a[4], static_cast<const uint16_t*>(HostPtr(a[2])));
    return 0;
}

// BeginPush(dwords) hands out room for raw hardware commands, EndPush(end) runs what the title wrote there:
// a primitive between two begin/end writes with its vertices inline or as vertex data, other methods as simple states.
HLE_STDCALL(D3DDevice_BeginPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    g_push_begin = ScratchPush(a[0] * 4);
    return g_push_begin;
}

// a primitive whose vertices came as an inline array, in the bound vertex format
static void DrawInline(uint32_t prim, const std::vector<uint32_t>& vertices) {
    if (vertices.empty()) return;
    uint32_t stride = VertexBytes();
    uint32_t bytes = uint32_t(vertices.size()) * 4;
    if (stride && bytes % stride == 0) DrawUp(prim, bytes / stride, vertices.data(), stride);
    else LOG_FIRST(8, "d3d: EndPush primitive %u dropped, %u bytes of vertices of %u", prim, bytes, stride);
}

// Vertex arrays as a push buffer sets them (SET_VERTEX_DATA_ARRAY_OFFSET 0x1720 and _FORMAT 0x1760, one per
// attribute) and the vertices a primitive takes from them by index (ARRAY_ELEMENT16 0x1800, ARRAY_ELEMENT32 0x1808,
// DRAW_ARRAYS 0x1810). Each vertex is read into the immediate primitive's slots and drawn like one (EndPrimitive):
// recorded push buffers (RunPushBuffer) draw their meshes this way (Ghost Recon 2's characters; 2026-11-19).
uint32_t g_array_offset[16] = {}, g_array_format[16] = {};
std::vector<uint32_t> g_array_indices;

static void ReadArrayAttribute(uint32_t slot, uint32_t index, float* out) {
    uint32_t f = g_array_format[slot], type = f & 0xF, size = (f >> 4) & 0xF, stride = f >> 8;
    out[0] = out[1] = out[2] = 0;
    out[3] = 1;
    uint32_t at = mem::VirtualFromPhysical(g_array_offset[slot] & 0x7FFFFFFF) + index * stride;
    switch (type) {
        case 0:  // UB_D3D: a D3DCOLOR, B G R A in memory
            if (size) {
                uint32_t c = R32(at);
                out[0] = ((c >> 16) & 0xFF) / 255.0f, out[1] = ((c >> 8) & 0xFF) / 255.0f;
                out[2] = (c & 0xFF) / 255.0f, out[3] = (c >> 24) / 255.0f;
            }
            break;
        case 4:  // UB_OGL: R G B A bytes
            for (uint32_t k = 0; k < size && k < 4; k++) out[k] = G<uint8_t>(at + k) / 255.0f;
            break;
        case 1:  // S1: signed shorts, normalized
            for (uint32_t k = 0; k < size && k < 4; k++) out[k] = std::max(-1.0f, int16_t(G<uint16_t>(at + k * 2)) / 32767.0f);
            break;
        case 5:  // S32K: signed shorts as they are
            for (uint32_t k = 0; k < size && k < 4; k++) out[k] = float(int16_t(G<uint16_t>(at + k * 2)));
            break;
        case 2:  // F: floats
            for (uint32_t k = 0; k < size && k < 4; k++) {
                uint32_t b = R32(at + k * 4);
                std::memcpy(&out[k], &b, 4);
            }
            break;
        case 6: {  // CMP: x 11, y 11, z 10 bits, signed, normalized
            uint32_t c = R32(at);
            int32_t x = int32_t(c << 21) >> 21, y = int32_t(c << 10) >> 21, z = int32_t(c) >> 22;
            out[0] = x / 1023.0f, out[1] = y / 1023.0f, out[2] = z / 511.0f;
            break;
        }
        default:
            break;
    }
}

static void DrawArrayPrimitive(uint32_t prim) {
    if (!prim || g_array_indices.empty()) return;
    uint32_t mask = 0;
    for (uint32_t s = 0; s < 16; s++)
        if (g_array_format[s] >> 4 & 0xF) mask |= 1u << s;  // a size: the attribute is on
    if (!(mask & 1)) {
        // no arrays of its own: a recorded push buffer indexes the streams bound before RunPushBuffer, as
        // DrawIndexedVertices does (the render thread copies 16 bit indices at once)
        static std::vector<uint16_t> idx;
        idx.clear();
        for (uint32_t i : g_array_indices) {
            if (i > 0xFFFF) {
                LOG_FIRST(4, "d3d: vertex array primitive with 32 bit indices over the bound streams dropped");
                return;
            }
            idx.push_back(uint16_t(i));
        }
        SyncDeferred();
        g_draws++;
        BeforeDraw(false);
        if (g_backend)
            g_backend->Draw(g_state, prim, 0, uint32_t(idx.size()), reinterpret_cast<const uint8_t*>(idx.data()));
        MaskAlso(prim, 0, uint32_t(idx.size()), reinterpret_cast<const uint8_t*>(idx.data()));
        return;
    }
    g_im_prim = prim;
    g_im_mask = mask;
    g_im_vertices.assign(g_array_indices.size() * 64, 0.0f);
    for (size_t v = 0; v < g_array_indices.size(); v++)
        for (uint32_t s = 0; s < 16; s++)
            if (mask >> s & 1) ReadArrayAttribute(s, g_array_indices[v], &g_im_vertices[v * 64 + s * 4]);
    EndPrimitive();
    g_im_vertices.clear();
}

static void RunCommands(uint32_t begin, uint32_t end) {
    constexpr uint32_t kBeginEnd = 0x17FC, kInlineArray = 0x1818;
    constexpr uint32_t kArrayOffsets = 0x1720, kArrayFormats = 0x1760, kArrayFormatsEnd = 0x17A0;
    constexpr uint32_t kElement16 = 0x1800, kElement32 = 0x1808, kDrawArrays = 0x1810;
    static std::vector<uint32_t> vertices;
    uint32_t prim = 0;
    // arrays are this run's own: the ones D3D sets for the bound streams are not tracked here
    std::fill(std::begin(g_array_format), std::end(g_array_format), 0u);
    g_array_indices.clear();
    for (uint32_t p = begin; begin && p + 4 <= end;) {
        // count in bits 18 to 28, bit 30 keeps the method for every value
        uint32_t head = R32(p), method = head & 0x1FFC, n = (head >> 18) & 0x7FF;
        p += 4;
        if ((head & 0xA0030003) || n * 4 > end - p) {  // anything but a method header
            LOG_FIRST(8, "d3d: pushed commands stop at %08X, %u bytes before the end", head, end - p);
            break;
        }
        for (uint32_t i = 0; i < n; i++, p += 4) {
            uint32_t m = head & 0x40000000 ? method : method + i * 4, v = R32(p);
            ApplyVisibilityMethod(m, v);
            if (m == kInlineArray) {
                if (prim) vertices.push_back(v);
            } else if (m == kBeginEnd) {
                if (!v && prim) {
                    if (!g_array_indices.empty()) DrawArrayPrimitive(prim);
                    else DrawInline(prim, vertices);
                }
                prim = v;
                vertices.clear();
                g_array_indices.clear();
                ApplyImmediate(m, v);
            } else if (m >= kArrayOffsets && m < kArrayFormats) {
                g_array_offset[(m - kArrayOffsets) / 4] = v;
            } else if (m >= kArrayFormats && m < kArrayFormatsEnd) {
                g_array_format[(m - kArrayFormats) / 4] = v;
            } else if (m == kElement16 || m == kElement16 + 4) {
                if (prim) g_array_indices.push_back(v & 0xFFFF), g_array_indices.push_back(v >> 16);
            } else if (m == kElement32 || m == kElement32 + 4) {
                if (prim) g_array_indices.push_back(v);
            } else if (m == kDrawArrays || m == kDrawArrays + 4) {
                if (prim)
                    for (uint32_t k = 0; k <= (v >> 24); k++) g_array_indices.push_back((v & 0xFFFFFF) + k);
            } else if (!ApplyConstant(m, v) && !ApplyImmediate(m, v) && m >> 2 < g_state.simple.size()) {
                SetSimple(m, v);
            }
        }
    }
}


HLE_STDCALL(D3DDevice_EndPush, 1) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    DrawCtx draw_ctx(ctx);  // F9: the game's stack at a kind's first draw
    if (g_push_capture && a[0] >= g_push_begin) {
        g_push_capture->push_back((a[0] - g_push_begin) / 4);
        for (uint32_t p = g_push_begin; p < a[0]; p += 4) g_push_capture->push_back(R32(p));
    }
    RunCommands(g_push_begin, a[0]);
    g_push_begin = 0;
    ScratchPush();
    return a[0];
}

// (push buffer, fixup): its commands run as EndPush runs a title's, after the ones pushed before it. D3DPushBuffer is
// Common, Data, Lock, Size; the library runs Size less its last dword.
HLE_STDCALL(D3DDevice_RunPushBuffer, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    DrawCtx draw_ctx(ctx);  // F9: the game's stack at a kind's first draw
    if (g_tracing && g_stack_seen.find('P') == std::string::npos) {  // F9: and at the first recorded push buffer
        g_stack_seen += 'P';
        LOGR("draw trace: game stack at the first RunPushBuffer (draw %llu)", (unsigned long long)g_draws);
        kernel::LogGuestStack(ctx, 128);
    }
    uint32_t data = R32(a[0] + 4), size = R32(a[0] + 12);
    LOG_FIRST(8, "d3d: RunPushBuffer %08X, %u bytes, first command %08X", data, size, size ? R32(data) : 0);
    if (a[1]) LOG_FIRST(1, "d3d: RunPushBuffer fixups are not applied");
    Walk(Dev(kDevPush));
    if (size >= 4) RunCommands(data, data + size - 4);
    return 0;
}

// frame buffer compression tiles are the console's memory controller's business
HLE_STDCALL(D3DDevice_SetTile, 2) { return 0; }

// D3DTILE: flags, memory, size, pitch, z start tag, z offset
constexpr uint32_t kTileMemory = 4;
constexpr uint32_t kTileSize = 8;
constexpr uint32_t kTilePitch = 12;
constexpr uint32_t kTileBytes = 24;
// tiles the library's CreateDevice sets
constexpr uint32_t kBackBufferTile = 0;
constexpr uint32_t kDepthTile = 1;
// surface header fields
constexpr uint32_t kSurfaceData = 4;
constexpr uint32_t kSurfaceSize = 16;

// (index, tile): the frame buffer memory a title wraps in its own textures, as 007 does for a depth texture
HLE_STDCALL(D3DDevice_GetTile, 2) {
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    uint32_t tile = a[1];
    std::memset(HostPtr(tile), 0, kTileBytes);
    uint32_t surface = 0;
    if (a[0] == kBackBufferTile) surface = g_buffers[1];
    if (a[0] == kDepthTile) surface = g_depth;
    if (!surface) return 0;
    uint32_t size = R32(surface + kSurfaceSize);
    uint32_t pitch = ((size >> 24 & 0xFF) + 1) * 64;
    uint32_t height = (size >> 12 & 0xFFF) + 1;
    W32(tile + kTileMemory, mem::VirtualFromPhysical(R32(surface + kSurfaceData)));
    W32(tile + kTileSize, pitch * height);
    W32(tile + kTilePitch, pitch);
    return 0;
}

// the library's Begin pushes the start of the primitive, here it is opened
HLE_STDCALL(D3DDevice_Begin, 1) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    Walk(Dev(kDevPush));
    g_im_prim = a[0];
    g_im_mask = 0;
    g_im_vertices.clear();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) | 0x800);
    return 0;
}
// the library's End pushes the end of the primitive, here it is drawn
HLE_STDCALL(D3DDevice_End, 0) {
    XDK_REQUIRE("d3d", XDK_KEY(CDevice_Flags));
    std::lock_guard<std::recursive_mutex> lock(g_lock);
    // XBE_PERF: what End costs (the profiler's biggest game thread function in Summit Strike, 2026-12-03): calls,
    // vertices and the commands read, the time reading them and drawing, once a second
    static struct {
        uint64_t calls = 0, vertices = 0, bytes = 0, prims[16] = {}, masks = 0;
        double walk = 0, draw = 0;
        std::unordered_map<uint32_t, uint32_t> callers;  // return address -> calls
        std::chrono::steady_clock::time_point since = std::chrono::steady_clock::now();
    } p;
    auto t0 = std::chrono::steady_clock::now();
    uint32_t from = g_walk, to = Dev(kDevPush);
    Walk(to);
    auto t1 = std::chrono::steady_clock::now();
    uint32_t prim = g_im_prim, vertices = uint32_t(g_im_vertices.size() / 64), mask = g_im_mask;
    EndPrimitive();
    auto t2 = std::chrono::steady_clock::now();
    SetDev(XDK_CDevice_Flags, Dev(XDK_CDevice_Flags) & ~0x1800u);
    if (diag::Perf()) {
        p.callers[R32(ctx.esp)]++;
        p.calls++, p.vertices += vertices, p.bytes += to > from ? to - from : 0, p.prims[prim & 15]++;
        p.masks |= uint64_t(mask) << ((p.calls & 3) * 16);
        p.walk += std::chrono::duration<double, std::milli>(t1 - t0).count();
        p.draw += std::chrono::duration<double, std::milli>(t2 - t1).count();
        double el = std::chrono::duration<double>(t2 - p.since).count();
        if (el >= 1.0) {
            LOGR("perf: End per second: %llu calls, %llu vertices (%.1f each), %.0f KB of commands read; reading %.2f ms, "
                 "drawing %.2f ms; prims: points %llu lines %llu tris %llu strip %llu fan %llu quads %llu; slots %016llX",
                 (unsigned long long)p.calls, (unsigned long long)p.vertices, p.calls ? double(p.vertices) / p.calls : 0.0,
                 p.bytes / 1024.0, p.walk / el, p.draw / el, (unsigned long long)p.prims[1],
                 (unsigned long long)(p.prims[2] + p.prims[3] + p.prims[4]), (unsigned long long)p.prims[5],
                 (unsigned long long)p.prims[6], (unsigned long long)p.prims[7], (unsigned long long)(p.prims[8] + p.prims[9]),
                 (unsigned long long)p.masks);
            std::vector<std::pair<uint32_t, uint32_t>> top(p.callers.begin(), p.callers.end());
            std::sort(top.begin(), top.end(), [](auto& x, auto& y) { return x.second > y.second; });
            std::string s;
            for (size_t i = 0; i < top.size() && i < 6; i++) {
                char t[32];
                std::snprintf(t, sizeof t, " %08X x%u", top[i].first, top[i].second);
                s += t;
            }
            LOGR("perf: End called from (return addresses):%s", s.c_str());
            p = {};
            p.since = t2;
        }
    }
    return 0;
}
