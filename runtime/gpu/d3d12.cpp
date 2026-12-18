// The title's Direct3D 8 calls drawn with Direct3D 12
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <cstdlib>
#include <set>
#include <windows.h>
#include <d3d12.h>
#include <d3d12sdklayers.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <bit>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <vector>
#include <condition_variable>
#include <deque>
#include <functional>
#include <thread>
#include <filesystem>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>

#include <imgui.h>
#include <backends/imgui_impl_dx12.h>
#include <backends/imgui_impl_win32.h>

#include "app/app.h"
#include "core/diag.h"
#include "core/log.h"
#include "gpu/backend.h"
#include "gpu/screen2d.h"
#include "gpu/smaa_shader.h"
#include "gpu/smaa_textures.h"
#include "gpu/ext.h"
#include "gpu/shaders.h"
#include "gpu/texture.h"
#include "gpu/texturedumper.h"
#include "gpu/vertex.h"
#include "kernel/kernel.h"

using Microsoft::WRL::ComPtr;

namespace gpu {

namespace {
std::mutex g_vram_lock;
ComPtr<IDXGIAdapter3> g_vram_adapter;  // the device's adapter, for VideoMemory
}  // namespace

bool VideoMemory(uint64_t& used, uint64_t& budget) {
    std::lock_guard<std::mutex> lock(g_vram_lock);
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (!g_vram_adapter || FAILED(g_vram_adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info)))
        return false;
    used = info.CurrentUsage;
    budget = info.Budget;
    return true;
}

namespace {

constexpr int kFrames = 3;
constexpr uint64_t kStaleFrames = 8;  // frames a target may go unused and still be read back
constexpr uint64_t kUploadSize = 64ull << 20;
// a draw starting with less than this left in the frame's ring waits for the GPU and starts the ring over
constexpr uint64_t kUploadReserve = 8ull << 20;
constexpr uint32_t kSrvCount = 3 * 32768;
constexpr uint32_t kSamplerCount = 2048;
constexpr uint32_t kRtvCount = 1024;
constexpr uint32_t kDsvCount = 256;
constexpr DXGI_FORMAT kBgra = DXGI_FORMAT_B8G8R8A8_UNORM;
constexpr uint32_t kQueries = 8192;  // occlusion queries in flight, several frames of counted draws
constexpr uint32_t kNoQuery = ~0u;

// perf diagnostic: where a frame's time goes, logged once a second with diag::Perf
using PerfClock = std::chrono::steady_clock;
double PerfMs(PerfClock::time_point t) {
    return std::chrono::duration<double, std::milli>(PerfClock::now() - t).count();
}
struct Perf {
    // milliseconds
    double draw = 0;
    double assemble = 0;
    double bind = 0;
    double sig = 0;
    double texup = 0;
    double compile = 0;
    double clear = 0;
    double copy = 0;
    double present = 0;
    double wait = 0;
    double swap = 0;
    double sync = 0;
    // counts and bytes
    uint64_t draws = 0;
    uint64_t verts = 0;
    uint64_t upload = 0;
    uint64_t overflow = 0;
    uint64_t sigs = 0;
    uint64_t sig_bytes = 0;
    uint64_t texups = 0;
    uint64_t texup_bytes = 0;
    uint64_t newtex = 0;
    uint64_t targets = 0;
    uint64_t rtups = 0;
    uint64_t shrinks = 0;
    uint64_t syncs = 0;
    uint64_t psos = 0;
    uint64_t shaders = 0;
    uint64_t raw = 0;
    uint64_t lates = 0;
};
Perf g_perf;
struct PerfScope {
    double& acc;
    bool on = diag::Perf();
    PerfClock::time_point t = on ? PerfClock::now() : PerfClock::time_point{};
    ~PerfScope() {
        if (on) acc += PerfMs(t);
    }
};

// Hitches (first use stutter; user, 2026-11-16): what the frames between two presents spent on the slow first use
// steps, always on (a clock read around each, and they are rare), logged by Present for a frame far over the usual
struct Hitch {
    double compile = 0, pso = 0, tex = 0;
    uint32_t shaders = 0, psos = 0, texs = 0;
};
Hitch g_hitch;
struct HitchScope {
    double& acc;
    PerfClock::time_point t = PerfClock::now();
    ~HitchScope() { acc += PerfMs(t); }
};

// once a present: a frame (present to present) more than kHitchOver past the usual (a running average of the others)
// is logged with what its steps took, and the session's totals; pauses and loads past a second are left out
void LogHitch() {
    constexpr double kHitchOver = 30, kHitchMax = 1000;
    static PerfClock::time_point last{};
    static double usual = 0;
    static uint32_t frames = 0, slow = 0;
    static double lost = 0, lost_compile = 0, lost_pso = 0, lost_tex = 0, lost_disc = 0;
    PerfClock::time_point now = PerfClock::now();
    double ms = last == PerfClock::time_point{} ? 0 : std::chrono::duration<double, std::milli>(now - last).count();
    last = now;
    uint32_t reads = 0;
    double disc = 0;
    kernel::TakeDiscReads(reads, disc);
    if (ms > 0 && ms < kHitchMax) {
        if (frames > 30 && ms > usual + kHitchOver) {
            slow++;
            lost += ms - usual;
            lost_compile += g_hitch.compile;
            lost_pso += g_hitch.pso;
            lost_tex += g_hitch.tex;
            lost_disc += disc;
            LOGR("hitch: %.0f ms frame (usual %.1f): %u shaders compiled %.0f ms, %u pipelines %.0f ms, %u new textures "
                 "%.0f ms, %u disc reads %.0f ms | session: %u slow, %.0f ms lost (compile %.0f, pipelines %.0f, "
                 "textures %.0f, disc %.0f)",
                 ms, usual, g_hitch.shaders, g_hitch.compile, g_hitch.psos, g_hitch.pso, g_hitch.texs, g_hitch.tex,
                 reads, disc, slow, lost, lost_compile, lost_pso, lost_tex, lost_disc);
        } else {
            usual = frames ? usual * 0.95 + ms * 0.05 : ms;
            frames++;
        }
    }
    g_hitch = Hitch{};
}

// F3 captures only with diag::CaptureDir set
bool CaptureOn() {
    if (diag::CaptureDir().empty()) LOG_FIRST(1, "capture: set XBE_CAPTURE_DIR");
    return !diag::CaptureDir().empty();
}

const char* kBlitHlsl = R"(
cbuffer B : register(b1) { float4 uvrect; float4 opts; };
Texture2D img : register(t0);
Texture2D lut : register(t1);
SamplerState ls : register(s0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uvrect.xy + t * uvrect.zw;
    return o;
}
float4 psmain(O i) : SV_Target {
    float4 c = 0;
    int n = max((int)opts.z, 1);
    float2 px = fwidth(i.uv);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++) c += img.SampleLevel(ls, i.uv + px * ((float2(x, y) + 0.5) / n - 0.5), 0);
    c /= n * n;
    c.rgb *= opts.w;
    if (opts.x > 0) c.rgb = float3(lut.Sample(ps, float2(c.r, 0.5)).r, lut.Sample(ps, float2(c.g, 0.5)).g, lut.Sample(ps, float2(c.b, 0.5)).b);
    return float4(c.rgb, opts.y > 0 ? c.a : 1);
}
)";

// Depth is reversed in a 32 bit float buffer: 1 at the near clip, 0 at the far one, where a float keeps its finest
// steps; a 24 bit buffer storing z / w lost the steps that told distant surfaces apart
constexpr DXGI_FORMAT kDepthTypeless = DXGI_FORMAT_R32G8X24_TYPELESS;
constexpr DXGI_FORMAT kDepthFormat = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
constexpr DXGI_FORMAT kDepthRead = DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS;
constexpr float kDepthFar = 0;

// HDR10 output (Settings::hdr_output, on a display with Windows HDR on): back buffers in PQ over BT.2020. The frame
// and the overlay are drawn into their own targets, then both into the back buffer: the game's SDR picture with white
// at Windows' SDR content brightness and its highlights stretched towards the display's peak, the overlay at SDR
// white. After the BLACK recomp's (same author and licence as this SDK).
constexpr DXGI_FORMAT kHdr10Format = DXGI_FORMAT_R10G10B10A2_UNORM;
constexpr DXGI_FORMAT kOutFrameFormat = DXGI_FORMAT_R16G16B16A16_UNORM;  // the frame before PQ
constexpr int kOutFrame = 0, kOutPanel = 1, kOutTargets = 2;
constexpr float kDefaultPaperNits = 200.0f;
constexpr float kDefaultPeakNits = 1000.0f;
constexpr float kMaxPeakNits = 4000.0f;  // brighter is a display without calibration reporting PQ's 10000
constexpr float kSdrWhiteUnit = 0.08f;   // Windows' SDR white level: 1000 is 80 nits

const char* kHdrHlsl = R"(
cbuffer P : register(b1) { float4 p0; float4 p1; };
Texture2D frame : register(t0);
Texture2D ui : register(t1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = t;
    return o;
}
static const float3 kLum = float3(0.2126, 0.7152, 0.0722);
static const float3x3 k709To2020 = {0.6274, 0.3293, 0.0433, 0.0691, 0.9195, 0.0114, 0.0164, 0.0880, 0.8956};
// gamma 2.2 as SDR monitors show it; sRGB's linear toe lifts the darks
float3 to_linear(float3 c) {
    return pow(c, 2.2);
}
// inverse Reinhard on luminance so hues keep: the brighter, the more it gains, white reaches most
float3 expand(float3 c, float most) {
    return c / (1 - dot(c, kLum) * (1 - 1 / most));
}
float3 pq(float3 nits) {
    float3 y = pow(saturate(nits / 10000), 0.1593017578125);
    return pow((0.8359375 + 18.8515625 * y) / (1 + 18.6875 * y), 78.84375);
}
// p0: SDR white nits, peak nits
float4 hdr10(O i) : SV_Target {
    int3 px = int3(i.p.xy, 0);
    float3 f = min(expand(to_linear(frame.Load(px).rgb), max(p0.y / p0.x, 1)) * p0.x, p0.y);
    float4 u = ui.Load(px);
    float3 panel = to_linear(u.a > 0 ? u.rgb / u.a : 0) * p0.x;
    return float4(pq(mul(k709To2020, lerp(f, panel, u.a))), 1);
}
)";

// the output showing monitor mon, false when no adapter has it
bool FindOutput(IDXGIFactory4* factory, HMONITOR mon, DXGI_OUTPUT_DESC1& desc) {
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; a++) {
        ComPtr<IDXGIOutput> output;
        for (UINT o = 0; adapter->EnumOutputs(o, &output) != DXGI_ERROR_NOT_FOUND; o++) {
            ComPtr<IDXGIOutput6> output6;
            if (FAILED(output.As(&output6)) || FAILED(output6->GetDesc1(&desc))) continue;
            if (desc.Monitor == mon) return true;
        }
    }
    return false;
}

// Windows' SDR content brightness on monitor mon, in nits
float SdrWhiteNits(HMONITOR mon) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    UINT32 path_count = 0, mode_count = 0;
    if (!GetMonitorInfoW(mon, &info)) return kDefaultPaperNits;
    if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &path_count, &mode_count) != ERROR_SUCCESS)
        return kDefaultPaperNits;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths(path_count);
    std::vector<DISPLAYCONFIG_MODE_INFO> modes(mode_count);
    if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &path_count, paths.data(), &mode_count, modes.data(), nullptr) !=
        ERROR_SUCCESS)
        return kDefaultPaperNits;
    for (UINT32 i = 0; i < path_count; i++) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        source.header.size = sizeof(source);
        source.header.adapterId = paths[i].sourceInfo.adapterId;
        source.header.id = paths[i].sourceInfo.id;
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS) continue;
        if (std::wcscmp(source.viewGdiDeviceName, info.szDevice) != 0) continue;
        DISPLAYCONFIG_SDR_WHITE_LEVEL white{};
        white.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SDR_WHITE_LEVEL;
        white.header.size = sizeof(white);
        white.header.adapterId = paths[i].targetInfo.adapterId;
        white.header.id = paths[i].targetInfo.id;
        if (DisplayConfigGetDeviceInfo(&white.header) != ERROR_SUCCESS) break;
        return float(white.SDRWhiteLevel) * kSdrWhiteUnit;
    }
    return kDefaultPaperNits;
}

const char* kDepthHlsl = R"(
Texture2D<float> img : register(t0);
SamplerState ps : register(s1);
struct O { float4 p : SV_Position; float2 uv : TEXCOORD0; };
O vs(uint id : SV_VertexID) {
    O o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
float psmain(O i) : SV_Depth { return img.SampleLevel(ps, i.uv, 0); }
)";

const char* kClearHlsl = R"(
cbuffer B : register(b1) { float4 colour; };
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float4 psmain() : SV_Target { return colour; }
)";

float Bits(uint32_t v) {
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

void Color(uint32_t argb, float* o) {
    o[0] = ((argb >> 16) & 255) / 255.0f;
    o[1] = ((argb >> 8) & 255) / 255.0f;
    o[2] = (argb & 255) / 255.0f;
    o[3] = (argb >> 24) / 255.0f;
}

// D3DBLEND, the console uses GL values
constexpr uint32_t kBlendDestColor = 0x306;  // D3DBLEND_DESTCOLOR

D3D12_BLEND Blend(uint32_t v, bool alpha) {
    switch (v) {
        case 0: return D3D12_BLEND_ZERO;
        case 1: return D3D12_BLEND_ONE;
        case 0x300: return alpha ? D3D12_BLEND_SRC_ALPHA : D3D12_BLEND_SRC_COLOR;
        case 0x301: return alpha ? D3D12_BLEND_INV_SRC_ALPHA : D3D12_BLEND_INV_SRC_COLOR;
        case 0x302: return D3D12_BLEND_SRC_ALPHA;
        case 0x303: return D3D12_BLEND_INV_SRC_ALPHA;
        case 0x304: return D3D12_BLEND_DEST_ALPHA;
        case 0x305: return D3D12_BLEND_INV_DEST_ALPHA;
        case kBlendDestColor: return alpha ? D3D12_BLEND_DEST_ALPHA : D3D12_BLEND_DEST_COLOR;
        case 0x307: return alpha ? D3D12_BLEND_INV_DEST_ALPHA : D3D12_BLEND_INV_DEST_COLOR;
        case 0x308: return D3D12_BLEND_SRC_ALPHA_SAT;
        case 0x8001: case 0x8003: return D3D12_BLEND_BLEND_FACTOR;
        case 0x8002: case 0x8004: return D3D12_BLEND_INV_BLEND_FACTOR;
        default: return D3D12_BLEND_ONE;
    }
}

// D3DBLENDOP, GL values
D3D12_BLEND_OP BlendOp(uint32_t v) {
    switch (v) {
        case 0x800A: return D3D12_BLEND_OP_SUBTRACT;
        case 0x800B: return D3D12_BLEND_OP_REV_SUBTRACT;
        case 0x8007: return D3D12_BLEND_OP_MIN;
        case 0x8008: return D3D12_BLEND_OP_MAX;
        default: return D3D12_BLEND_OP_ADD;
    }
}

// D3DCMP_NEVER 0x200 to D3DCMP_ALWAYS 0x207, D3D12's order from 1
D3D12_COMPARISON_FUNC Cmp(uint32_t v) {
    uint32_t n = v >= 0x200 && v <= 0x207 ? v - 0x200 : 7;
    return D3D12_COMPARISON_FUNC(n + 1);
}

// D3DSTENCILOP, GL values
D3D12_STENCIL_OP StencilOp(uint32_t v) {
    switch (v) {
        case 0: return D3D12_STENCIL_OP_ZERO;
        case 0x1E01: return D3D12_STENCIL_OP_REPLACE;
        case 0x1E02: return D3D12_STENCIL_OP_INCR_SAT;
        case 0x1E03: return D3D12_STENCIL_OP_DECR_SAT;
        case 0x150A: return D3D12_STENCIL_OP_INVERT;
        case 0x8507: return D3D12_STENCIL_OP_INCR;
        case 0x8508: return D3D12_STENCIL_OP_DECR;
        default: return D3D12_STENCIL_OP_KEEP;
    }
}

// D3DTADDRESS: 1 wrap, 2 mirror, 3 clamp, 4 border, 5 clamp to edge
D3D12_TEXTURE_ADDRESS_MODE Address(uint32_t v) {
    switch (v) {
        case 2: return D3D12_TEXTURE_ADDRESS_MODE_MIRROR;
        case 3: case 5: return D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        case 4: return D3D12_TEXTURE_ADDRESS_MODE_BORDER;
        default: return D3D12_TEXTURE_ADDRESS_MODE_WRAP;
    }
}

DXGI_FORMAT HostFormat(Host h) {
    switch (h) {
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        case Host::R32F: return DXGI_FORMAT_R32_FLOAT;
        default: return DXGI_FORMAT_B8G8R8A8_UNORM;
    }
}

constexpr uint32_t kFmtD16 = 0x2C;     // D3DFMT_D16
constexpr uint32_t kFmtLinD16 = 0x30;  // D3DFMT_LIN_D16

// TexInfo::shadow of a depth texture
uint8_t ShadowDepthKind(uint32_t format) { return format == kFmtD16 || format == kFmtLinD16 ? 2 : 1; }

// bytes per row of a 32 bit surface in guest memory, rounded to 64
uint32_t GuestPitch(uint32_t width) { return (width * 4 + 63) & ~63u; }

// rows of a texture upload start D3D12_TEXTURE_DATA_PITCH_ALIGNMENT apart
uint32_t UploadPitch(uint32_t row_bytes) { return (row_bytes + 255) & ~255u; }

D3D12_RESOURCE_DESC BufferDesc(uint64_t bytes) {
    D3D12_RESOURCE_DESC bd{};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    return bd;
}

// one level, one sample: callers set Flags where they differ
D3D12_RESOURCE_DESC Texture2DDesc(DXGI_FORMAT fmt, uint64_t w, uint32_t h) {
    D3D12_RESOURCE_DESC td{};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    return td;
}

// MemSig hashes a surface up to kSigWholeMax bytes whole, a bigger one as evenly spaced samples
constexpr uint32_t kSigWholeMax = 65536;
constexpr uint32_t kSigSamples = 64;
constexpr uint32_t kSigSampleBytes = 64;

uint64_t MemSig(uint32_t data, uint32_t total) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(data));
    uint64_t sig = Hash(&total, sizeof(total));
    g_perf.sigs++;
    g_perf.sig_bytes += total <= kSigWholeMax ? total : kSigSamples * kSigSampleBytes;
    if (total <= kSigWholeMax) return Hash(p, total, sig);
    for (uint32_t i = 0; i < kSigSamples; i++) {
        const uint8_t* sample = p + uint64_t(total - kSigSampleBytes) * i / (kSigSamples - 1);
        sig = Hash(sample, kSigSampleBytes, sig);
    }
    return sig;
}

// MemSig samples a big surface and misses small writes (XFONT text): after a Sync every byte is compared
bool Changed(const Target& t) {
    if (t.drawn || t.read.empty()) return false;
    uint32_t row = t.gw * 4;
    uint32_t pitch = GuestPitch(t.gw);
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        if (std::memcmp(p + size_t(y) * pitch, &t.read[size_t(y) * row], row)) return true;
    }
    return false;
}

// a lock alone proves nothing, reads lock too: only changed bytes mean the CPU wrote it
bool LatchCpuWrite(Target& t) {
    uint64_t e = DirtyEpoch(t.data);
    if (e <= t.epoch) return false;
    t.epoch = e;
    uint64_t sig = MemSig(t.data, t.bytes);
    if (sig == t.sig && !Changed(t)) return false;
    t.sig = sig;
    return true;
}

struct Tex {
    ComPtr<ID3D12Resource> res;
    TextureDesc d;
    DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN;
    uint32_t levels = 1;
    uint64_t sig = 0;
    uint64_t frame = 0;
    uint64_t palette = 0;  // hash of the colours a P8 texture was decoded with
    uint8_t flags = 0;  // Extension::Decoded's
    const Tex* swap = nullptr;  // the texture pack's image drawn in its place
    uint64_t pack_key = 0;      // its pack image is still loading
    uint64_t key = 0;           // its bytes' name (texturedumper Key), 0 none
    uint32_t pack_gen = 0;      // texturedumper::Generation the key was taken at, 0 after new bytes
};

constexpr int kAoConstants = 24;  // kAoHlsl's cbuffer A: proj, zp, vp, opt, fog, fogp

struct PsoKey {
    uint64_t vs;
    uint64_t ps;
    uint32_t regs;
    uint32_t topo;
    uint32_t has_rt;
    uint32_t has_ds;
    uint32_t elements[16];  // per register: DXGI format, buffer << 8, offset << 16
    uint32_t blend;
    uint32_t src;
    uint32_t dst;
    uint32_t op;
    uint32_t wmask;
    uint32_t zen;
    uint32_t zwrite;
    uint32_t zfunc;
    uint32_t sten;
    uint32_t sfunc;
    uint32_t smask;
    uint32_t swmask;
    uint32_t sfail;
    uint32_t szfail;
    uint32_t spass;
    uint32_t cull;
    uint32_t ccw;
    uint32_t fill;
    int32_t zbias;
    float zslope;
    uint32_t rtfmt;
    uint32_t sprite;  // DrawShaders::sprite
    uint32_t samples;  // the bound targets' (MSAA)
};

// Blit's settings past the source and its rectangle
struct BlitOptions {
    bool gamma = false;       // through the gamma lookup
    bool alpha = false;       // the source's alpha, else 1
    uint32_t taps = 1;        // n x n box filter per pixel
    float mul = 1;            // colour scale
    DXGI_FORMAT rtv = kBgra;  // the target's format
    bool over = false;        // premultiplied over the target, which keeps its alpha
    uint32_t samples = 1;     // the target's (MSAA)
};

// Shrink's settings past the source and the size
struct ShrinkOptions {
    uint32_t taps = 1;
    // into: a copy from an earlier call to draw over again, in state into_state
    ID3D12Resource* into = nullptr;
    D3D12_RESOURCE_STATES into_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    float mul = 1;
};

// a draw's four texture stages: BindStageTexturesAndTargets fills them, the constants, views and samplers read them
struct DrawTextures {
    TexInfo info[4];
    D3D12_SHADER_RESOURCE_VIEW_DESC sv[4];
    ID3D12Resource* res[4];
    bool rt[4] = {};            // stage samples a render target
    float k[4] = {1, 1, 1, 1};  // Extension::Sample's k
    float wide[4] = {};         // host texels per console texel of a target read into a smaller one, 0 otherwise
};

// what the last draw set on the command list, so the next one sets only what differs; anything else that sets them
// clears it
struct DrawBinds {
    ID3D12PipelineState* pso = nullptr;
    D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    bool rasterizer = false;  // viewport and scissor hold
    D3D12_VIEWPORT viewport{};
    D3D12_RECT scissor{};
    bool output = false;  // blend and stencil hold
    float blend[4] = {};
    uint32_t stencil = 0;
    D3D12_GPU_VIRTUAL_ADDRESS vsc = 0;  // root constant buffers
    D3D12_GPU_VIRTUAL_ADDRESS dc = 0;
    uint32_t views = UINT32_MAX;  // root descriptor table slots
    uint32_t samplers = UINT32_MAX;
};

// the last targets EnsureTarget and FindTarget marked used, so target_used_ is written once a frame each
struct UsedTarget {
    uint32_t data = 0;
    uint64_t frame = UINT64_MAX;
};

// a draw's shaders: what they are made from, their cache keys, the hashes Compile returned and the compiled blobs
struct DrawShaders {
    bool prog = false;  // a vertex program, else the fixed function pipeline
    bool quad = false;
    bool fixed_transform = false;  // fixed function on untransformed vertices: the shader reads matrices and lights
    bool sprite = false;           // a program's points drawn as point sprites (SpriteHlsl)
    FixedKey fk;
    uint64_t vkey = 0;
    uint64_t vh = 0;
    uint64_t pkey = 0;
    uint64_t ph = 0;
    ID3DBlob* vs_code = nullptr;
    ID3DBlob* ps_code = nullptr;
};

// the render target's console size in pixels, or the depth buffer's without one
struct GuestExtent {
    uint32_t w;
    uint32_t h;
};

class D3D12Backend final : public Backend, public Context {
public:
    static inline D3D12Backend* g_instance = nullptr;  // SaveCachesAtExit's
    void SaveCachesForExit() { SaveCaches(true); }
    bool Init(uint32_t width, uint32_t height) override;
    void Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
               uint32_t stencil) override;
    void Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) override;
    void Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects, uint32_t dst_points,
              float src_kx, float src_ky) override;
    void Present(const Surface& front) override;
    void WaitGpuFrame(uint64_t n) override;
    void Sync(uint32_t data, uint32_t size) override;
    void SyncLate(uint32_t data) override;
    bool DeliverLate(uint32_t data) override;
    void RecordLate(uint32_t data) override;
    void Flush() override;
    void SetGamma(const uint8_t* ramp) override;
    void ClearReport() override { counted_.clear(); }
    // done once the list being recorded, the next fence value, has run
    void GetReport(uint32_t report) override { reports_.push_back({report, counted_, fence_value_ + 1}); }

    ID3D12Device* Device() override { return dev_.Get(); }
    ID3D12GraphicsCommandList* List() override { return cl_.Get(); }
    void Release(ComPtr<ID3D12Resource> r) override { CurrentFrame().garbage.push_back(std::move(r)); }
    D3D12_CPU_DESCRIPTOR_HANDLE View(const Target& t) override { return Cpu(rtv_heap_.Get(), t.view, rtv_inc_); }
    void Unbind() override { bound_rt_ = bound_ds_ = nullptr; }
    void Capture(Target& t, const char* tag, float mul) override;
    float Scale() const override { return scale_; }
    void GuestSize(uint32_t& w, uint32_t& h) const override {
        w = guest_w_;
        h = guest_h_;
    }
    uint64_t Presents() const override { return presents_; }

private:
    struct Frame {
        ComPtr<ID3D12CommandAllocator> alloc;
        ComPtr<ID3D12Resource> upload;
        uint8_t* map = nullptr;
        uint64_t used = 0;
        uint64_t fence = 0;
        std::vector<ComPtr<ID3D12Resource>> garbage;
        uint32_t srv = 0;
    };
    struct Alloc {
        ID3D12Resource* res;
        uint64_t off;
        uint8_t* cpu;
        D3D12_GPU_VIRTUAL_ADDRESS gpu;
    };

    Alloc Upload(uint64_t size, uint64_t align = 256);
    Frame& CurrentFrame() { return frames_[frame_ % kFrames]; }
    uint32_t AllocSrvSlots(uint32_t n);
    D3D12_CPU_DESCRIPTOR_HANDLE Cpu(ID3D12DescriptorHeap* h, uint32_t i, uint32_t inc) {
        auto c = h->GetCPUDescriptorHandleForHeapStart();
        c.ptr += size_t(i) * inc;
        return c;
    }
    D3D12_GPU_DESCRIPTOR_HANDLE Gpu(ID3D12DescriptorHeap* h, uint32_t i, uint32_t inc) {
        auto g = h->GetGPUDescriptorHandleForHeapStart();
        g.ptr += uint64_t(i) * inc;
        return g;
    }
    void Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) override;
    void Begin();
    void Submit(bool wait);
    void WaitFence(uint64_t value);
    void SetFullViewport(uint32_t w, uint32_t h);
    void SetBlitTarget(D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h);
    void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], bool gamma, bool alpha, uint32_t taps = 1,
              float mul = 1, DXGI_FORMAT rtv = kBgra) override {
        Blit(src, fmt, uvrect, BlitOptions{.gamma = gamma, .alpha = alpha, .taps = taps, .mul = mul, .rtv = rtv});
    }
    void Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], const BlitOptions& o);
    uint32_t EnsureBlitSamplers();
    void DrawFullScreen(ID3D12PipelineState* pso, D3D12_GPU_VIRTUAL_ADDRESS cb, uint32_t srv_slot,
                        std::optional<uint32_t> sampler_slot = {});
    ID3D12Resource* Feedback(Target& t) override;
    void Resolve(Target& t) {
        if (t.range != 1 && ext_) ext_->Resolve(*this, t);
    }
    // Pass, then its step
    void Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w,
              uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3], const float p[8],
              float blend) override;
    // MSAA: the sample count the adapter has for the asked one; a target's one sample copy in state want, made
    // again when drawn since (the target itself when it has one sample); the depth one's pipeline
    uint32_t Samples(uint32_t want);
    ID3D12Resource* Single(Target& t, D3D12_RESOURCE_STATES want);
    bool EnsureSingle(Target& t);
    ID3D12PipelineState* EnsureDepthPipeline(uint32_t src_samples, uint32_t dst_samples);
    // Pass with the vertex shader vs of hlsl in place of its "vs"
    void PassWith(const char* hlsl, const char* vs, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh,
                  uint32_t w, uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3], const float p[8],
                  float blend);
    ID3D12PipelineState* EnsurePassPipeline(const char* hlsl, const char* vs, const char* entry, DXGI_FORMAT rtv,
                                            float blend);
    // Draw, in call order, each callee right after its caller
    bool DepthCopy(const State& s);
    ID3D12PipelineState* EnsureDepthCopyPipeline();
    void DrawDepthCopy(Target& src, Target& dst, ID3D12PipelineState* pso);
    bool AssembleDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices,
                      Assembled& a);
    bool BindTargets(const State& s);
    void EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh);
    bool BindStageTexturesAndTargets(const State& s, DrawTextures& stages);
    uint64_t stage0_key_ = 0;  // the draw being made: its stage 0 texture's key (texturedumper::DrawnBoxes)
    // ... its place on the game's 4:3 canvas (screen2d::CanvasBox), for GameInfo::texture_swap and DrawnBoxes
    float draw_box_[4] = {};
    bool draw_boxed_ = false;
    ID3D12Resource* BindTexture(const State& s, int stage, DrawTextures& stages);
    ID3D12Resource* BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, bool box,
                                      DrawTextures& stages);
    ID3D12Resource* BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                     DrawTextures& stages);
    // the depth target t read as a 32-bit colour texture of console format fmt: the bytes the console's memory held
    // (D24S8: stencil, then the depth's low, middle and top bytes), each target's copy made again once drawn since
    struct DepthColour {
        ComPtr<ID3D12Resource> res;
        D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        uint32_t rtv = UINT32_MAX, fmt = 0;
        ID3D12Resource* src = nullptr;
        uint64_t writes = ~0ull;
    };
    std::unordered_map<uint32_t, DepthColour> depth_colour_;
    ID3D12Resource* DepthAsColour(Target& t, uint32_t fmt);
    bool CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key);
    void UploadTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p, const uint32_t* colours,
                       bool same);
    void UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px, uint32_t pitch);
    void LatchPackKey(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint32_t* colours);
    void LatchPackImage(Tex& tx);
    void CreatePackTexture(Tex& r, const texturedumper::Image& img);
    void ReleasePackTextures();
    void EnsurePixelShader(const PixelKey& pk, DrawShaders& sh);
    void BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k);
    void KeyDepthStencil(const State& s, const Assembled& a, PsoKey& k);
    ID3D12PipelineState* EnsurePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps);
    void FillPipelineDesc(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps, D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const;
    void ExpandPoints(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, bool sprite);
    void ExpandLines(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d);
    float TargetScale() const;  // host pixels per console pixel of the bound target
    float RenderTargetShift(const State& s, const DrawShaders& sh) const;
    void FillDepthConstants(const State& s, const DrawShaders& sh, const PsoKey& k, DrawConstants& c) const;
    uint8_t* UploadVertexConstants(const State& s);
    void UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k, const DrawTextures& stages,
                         GuestExtent size, DrawConstants& c);
    void FillTextureConstants(const State& s, const DrawShaders& sh, const DrawTextures& stages, DrawConstants& c);
    void FillTexelConstants(int i, const TextureDesc& d, const DrawTextures& stages, DrawConstants& c);
    void CaptureDraw(const State& s, uint32_t prim, uint32_t count, const PsoKey& k, const DrawConstants& c,
                     const DrawTextures& stages);
    void CaptureTextures(const State& s, const DrawTextures& stages);
    void EndDrawCapture(const State& s, const Assembled& a, uint32_t count, const DrawConstants& c);
    void CaptureInputs(const State& s, const Assembled& a, const DrawConstants& c);
    void CaptureShaders(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk);
    void CaptureShader(const char* kind, uint64_t key, const std::string& src);
    void SetTextureViewsAndSamplers(const State& s, const Assembled& a, DrawTextures& stages);
    uint32_t EnsureViewSet(const DrawTextures& stages);
    uint32_t EnsureStageSamplers(const State& s, const DrawTextures& stages, bool clamp, bool fixed);
    void SetViewportScissor(const State& s, uint32_t gw);
    void SetBlendFactorStencilRef(const State& s);
    void UpdateTargetUsed(uint32_t data);
    void DrawGeometry(const Assembled& a);
    void UploadVertexBuffers(const Assembled& a);
    // visibility tests
    bool EnsureQueries();
    uint32_t BeginCountedDraw(const State& s);
    void EndCountedDraw(uint32_t query);
    float SamplesPerPixel() const;
    void DeliverReports();
    // shaders by source hash: Compile returns the bytecode and sets hash
    ID3DBlob* Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash);
    // Blit's pipeline
    ID3D12PipelineState* EnsureBlitPipeline(DXGI_FORMAT rtv, bool over = false, uint32_t samples = 1);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC FullScreenPipelineDesc(ID3DBlob* vs, ID3DBlob* ps, DXGI_FORMAT rtv,
                                                              uint32_t samples = 1) const;
    // Init, in order, each callee right after its caller
    bool CreateDevice();
    bool CreateSwapChain(HWND hwnd);
    void CreateHeaps();
    uint32_t CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE t, uint32_t n, bool visible, ComPtr<ID3D12DescriptorHeap>& out);
    void CreateBackBufferViews();
    bool CreateRootSignature();
    void CreateFrames();
    void CreateGammaLut();
    void LoadSettings();
    // Present, in call order, each callee right after its caller; DrawFrame runs the two after it
    void FinishCapture(const Surface& front);
    void StartCapture();
    void ResizeSwap();
    // HDR10 output: the window's display (its HDR, peak and SDR white), the back buffers' format and colour space,
    // the frame and overlay targets and the pass that puts both into the back buffer
    void UpdateHdrDisplay();
    bool ResizeBackBuffers(uint32_t w, uint32_t h, DXGI_FORMAT fmt, DXGI_COLOR_SPACE_TYPE space);
    bool EnsureOutTargets();
    void DrawHdrFrame(Target* t, ID3D12Resource* shown, D3D12_CPU_DESCRIPTOR_HANDLE bb);
    void UploadGammaRamp();
    void DrawFrame(Target* t, uint32_t bi);
    // SMAA over the frame (src readable): its blended copy, null when it cannot run; then its steps
    ID3D12Resource* Smaa(ID3D12Resource* src, DXGI_FORMAT fmt, uint32_t w, uint32_t h);
    bool EnsureSmaaLookups();
    bool CreateLookupTexture(ComPtr<ID3D12Resource>& r, DXGI_FORMAT fmt, uint32_t w, uint32_t h, uint32_t bpp,
                             const uint8_t* data);
    bool EnsureSmaaTargets(DXGI_FORMAT fmt, uint32_t w, uint32_t h);
    void BlitFrame(Target& t, ID3D12Resource* shown, DXGI_FORMAT out = kBgra);
    // ambient occlusion, then its steps
    void Occlusion(const State& s, const float p[kOcclusionParams], const Surface* smoke = nullptr, uint32_t stage = 3) override;
    float ao_kept_[kAoConstants] = {};  // Occlusion stage 1's constants and rect, for stage 2
    D3D12_RECT ao_kept_rect_{};
    bool ao_ready_ = false;
    bool EnsureAoTargets(uint32_t w, uint32_t h);
    bool DrawAoPass(const char* entry, DXGI_FORMAT out, uint32_t samples, bool multiply, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                    ID3D12Resource* depth, ID3D12Resource* src, const float c[kAoConstants], const D3D12_RECT& rect, uint32_t w,
                    uint32_t h, ID3D12Resource* mask = nullptr, DXGI_FORMAT mask_fmt = DXGI_FORMAT_B8G8R8A8_UNORM);
    void RenderUi();
    void ReleaseOldTextures();
    void ResetFrame();
    void CountFps();
    void ApplySettings();
    ComPtr<ID3D12Resource> Shrink(ID3D12Resource* src, D3D12_RESOURCE_STATES& st, DXGI_FORMAT fmt, uint32_t w,
                                  uint32_t h, const ShrinkOptions& o = {});
    bool ReadBack(ID3D12Resource* res, uint32_t w, uint32_t h, std::vector<uint8_t>& out);
    void CapStep(const Surface& rt);
    // a resource CapSave shrinks to w x h and writes, in state *state, colour times mul
    struct CapImage {
        ID3D12Resource* res;
        D3D12_RESOURCE_STATES* state;
        DXGI_FORMAT fmt;
        uint32_t w;
        uint32_t h;
        float mul = 1;
    };
    void CapSave(const CapImage& img, const char* name);
    void CapSave(Target& t, const char* name, bool host = false);  // host: at the target's host size
    // F8 (diagnostic): the last kHistory presented frames (about 3 s), kept at a quarter size, saved as BMPs under
    // frames\<time> with frames.txt: each frame's AO (laid or not, its fog range). 12 frames missed a one second dark
    // flash on dying: the key comes well after it (user, 2026-11-27)
    static constexpr uint32_t kHistory = 300;
    ComPtr<ID3D12Resource> hist_[kHistory];
    struct HistInfo {
        uint64_t present = 0;
        bool ao = false;
        float fog[4] = {};
    } hist_info_[kHistory];
    uint32_t hist_n_ = 0, hist_w_ = 0, hist_h_ = 0;
    bool frame_ao_ = false;          // the occlusion laid over the scene this frame
    float frame_ao_fog_[4] = {};     // ... its fog

    void HistoryFrame(Target& t);
    void SaveHistory();
    // a surface's place in targets_: its key, console size and entry, end when it has none
    struct TargetSlot {
        uint32_t data;
        uint64_t key;
        uint32_t gw;
        uint32_t gh;
        std::unordered_map<uint64_t, Target>::iterator it;
        bool sized;  // the entry is there at the surface's size
    };
    Target* FindTarget(const Surface& s, bool depth);
    Target* EnsureTarget(const Surface& s, bool depth);
    // EnsureTarget's steps, in call order
    TargetSlot FindTargetSlot(const Surface& s, bool depth, uint64_t alt);
    uint64_t SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const;
    bool TargetStale(uint32_t data) const;
    void ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it);
    bool CreateTargetResource(Target& t, const Surface& s);
    bool CreateTargetView(Target& t);
    // UploadTarget, then its step
    void UploadTarget(Target& t, const Surface& s);
    ComPtr<ID3D12Resource> CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w, uint32_t h);
    // Clear's arguments past the state
    struct ClearArgs {
        uint32_t count;
        const uint8_t* rects;
        uint32_t flags;
        uint32_t color;
        float z;
        uint32_t stencil;
    };
    void ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<D3D12_RECT>& rs);
    void ClearChannels(Target& t, const float col[4], uint8_t mask, const std::vector<D3D12_RECT>& rs);
    ID3D12PipelineState* EnsureClearPipeline(DXGI_FORMAT rtv, uint8_t mask, uint32_t samples = 1);
    // Copy's guest lists: count src_rects, dst_points 0 or one per rect
    struct CopyList {
        uint32_t count;
        uint32_t src_rects;
        uint32_t dst_points;
        float kx = 1, ky = 1;  // Copy's src_kx, src_ky
    };
    void CopyByDraw(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state, Target& dst_t,
                    const CopyList& l);
    void CopyByRegion(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state, Target& dst_t,
                      const CopyList& l);
    // the target as a guest sized BGRA copy source, and the shrunk copy that holds it when it is not one already
    struct CopySource {
        ID3D12Resource* res;
        ComPtr<ID3D12Resource> down;
    };
    CopySource PrepareCopySource(Target& t, const ShrinkOptions& o);
    // RecordLate's steps, under late_lock_
    struct Late;
    void ResetLate(Late& l, const Target& t);
    ID3D12Resource* PrepareLateSource(Target& t, Late& l);
    void RecordLateCopy(Late& l, uint32_t slot, ID3D12Resource* src);

    ComPtr<IDXGIFactory4> factory_;
    ComPtr<ID3D12Device> dev_;
    // XBE_D3D12_DEBUG: the debug layer's errors and warnings into the log, each message id once
    ComPtr<ID3D12InfoQueue> info_queue_;
    std::unordered_set<int> logged_debug_ids_;
    void LogDebugMessages();
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<IDXGISwapChain3> swap_;
    ComPtr<ID3D12Resource> bb_[kFrames];
    ComPtr<ID3D12Fence> fence_;
    HANDLE event_ = nullptr;
    uint64_t fence_value_ = 0;
    Frame frames_[kFrames];
    uint64_t frame_ = 0;
    // texture view sets made since the descriptor ring last started over, by a hash of their resources and views, to
    // their first slot; resources freed in that time go to the frame's garbage, so no other one takes their address
    std::unordered_map<uint64_t, uint32_t> view_sets_;
    uint64_t view_sets_frame_ = UINT64_MAX;
    // the constants last uploaded in this command list, reused while a draw's are the same; 0 after a submit
    decltype(State::vsc) last_vsc_{};
    D3D12_GPU_VIRTUAL_ADDRESS last_vsc_gpu_ = 0;
    DrawConstants last_dc_{};
    D3D12_GPU_VIRTUAL_ADDRESS last_dc_gpu_ = 0;
    ComPtr<ID3D12GraphicsCommandList> cl_;
    ComPtr<ID3D12DescriptorHeap> srv_heap_;
    ComPtr<ID3D12DescriptorHeap> smp_heap_;
    ComPtr<ID3D12DescriptorHeap> rtv_heap_;
    ComPtr<ID3D12DescriptorHeap> dsv_heap_;
    ComPtr<ID3D12DescriptorHeap> ui_heap_;
    uint32_t srv_inc_ = 0;
    uint32_t smp_inc_ = 0;
    uint32_t rtv_inc_ = 0;
    uint32_t dsv_inc_ = 0;
    std::vector<uint32_t> free_rtv_;
    std::vector<uint32_t> free_dsv_;
    ComPtr<ID3D12RootSignature> root_;
    std::unordered_map<uint64_t, ComPtr<ID3DBlob>> blobs_;
    std::unordered_map<uint64_t, uint64_t> shader_src_;  // vertex and pixel program keys to source hash
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> psos_;
    // Stand-ins (2026-12-14, a first play's flicker: the weapon and walls gone 4-6 frames each time they needed a new
    // shader or pipeline, 311 such frames in one run of the training area): the pipeline each piece (its stage 0
    // texture, primitive and vertex layout) was last drawn with. While its new shaders or pipeline are still being made,
    // a piece drawn in the last kStandInFrames is drawn with that one (last frame's look for a few frames) instead of
    // being left out. Only a pipeline that fits: the same vertex layout, topology, targets and kind of shader
    struct StandIn {
        PsoKey k;
        ID3D12PipelineState* pso;
        uint64_t frame;
        bool prog, quad, fixed_transform, sprite;
    };
    // the general shaders (GeneralPixelHlsl): a fixed function draw whose own shaders still compile is drawn with
    // them, its setup in the constants (general_pk_ set for UploadConstants while such a draw is made)
    ID3D12PipelineState* GeneralPipeline(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk,
                                         const char*& why);
    const PixelKey* general_pk_ = nullptr;
    uint64_t general_draws_ = 0;
    uint64_t general_wait_frame_ = ~0ull;  // the frame general_wait_left_ is for
    std::chrono::steady_clock::duration general_wait_left_{};
    static constexpr uint64_t kStandInFrames = 120;
    static constexpr auto kStandInWait = std::chrono::milliseconds(250);
    std::unordered_map<uint64_t, StandIn> stand_ins_;
    uint64_t stand_in_draws_ = 0;
    // the disk caches beside the exe (cache\): compiled shaders, one file appended to, all read in at start; and the
    // driver's pipeline library, written back now and then while new pipelines go in (LoadCaches, SaveCaches)
    FILE* shader_cache_ = nullptr;
    ComPtr<ID3D12PipelineLibrary> pso_lib_;
    std::vector<uint8_t> pso_lib_blob_;  // the library reads from it while it lives
    bool pso_lib_dirty_ = false;
    std::chrono::steady_clock::time_point pso_lib_saved_{};
    void LoadCaches();
    void SaveCaches(bool now);
    // background compiling and building (StartWorkers): the jobs, and what came back, by hash
    std::mutex async_lock_;
    std::condition_variable async_wake_;
    std::deque<std::function<void()>> async_jobs_;
    std::condition_variable pipe_wake_;  // the pipeline thread's (AsyncPipeline)
    std::deque<std::function<void()>> pipe_jobs_;
    void AsyncPipeline(std::function<void()> job);
    std::condition_variable general_wake_;  // the general shaders' compile thread (AsyncGeneral)
    std::deque<std::function<void()>> general_jobs_;
    void AsyncGeneral(std::function<void()> job);
    std::unordered_map<uint64_t, ComPtr<ID3DBlob>> shader_done_;
    std::unordered_set<uint64_t> shader_pending_;
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> pso_done_;
    std::unordered_set<uint64_t> pso_pending_;
    void StartWorkers();
    void Async(std::function<void()> job, bool ahead = false);  // ahead: before the jobs waiting (the warm up)
    // the pipeline library is used by the render thread and the workers (warm up)
    std::mutex lib_lock_;
    // A frame with a draw left out for a shader or pipeline still being made is not shown: the last whole one stays up
    // (at most kHoldMax), so a first effect comes in a frame late instead of the object flickering out (SCDA's, 2026-12-13)
    bool skipped_frame_ = false;
    bool shown_ = false;
    std::chrono::steady_clock::time_point shown_t_{};
    // every pipeline drawn, kept in cache\pipeline_keys.bin and built by the workers at the next start, before it is drawn
    FILE* pso_keys_ = nullptr;
    std::unordered_set<uint64_t> pso_keys_known_;
    std::chrono::steady_clock::time_point pso_lib_stored_{};  // the last new pipeline put in the library
    void RememberPipeline(const PsoKey& k, uint64_t h);
    void WarmPipelines(std::vector<PsoKey> keys);
    ID3DBlob* TakeShader(uint64_t hash);
    ID3DBlob* CompileAsync(std::string src, const char* entry, const char* profile, uint64_t& hash,
                           uint32_t flags = D3DCOMPILE_OPTIMIZATION_LEVEL1, bool own_thread = false);
    void CacheShader(uint64_t hash, ID3DBlob* code);
    std::unordered_map<uint64_t, uint32_t> samplers_;
    uint32_t smp_used_ = 0;
    std::unordered_map<uint64_t, Target> targets_;
    std::unordered_map<uint32_t, uint64_t> target_used_;  // target address to the frame it was last used
    std::array<UsedTarget, 4> recent_used_{};
    uint32_t recent_used_next_ = 0;
    DrawBinds binds_;
    std::unordered_map<uint64_t, Tex> textures_;  // by data address, a P8 texture's with its palette's above
    std::unordered_map<uint64_t, Tex> pack_textures_;  // texture pack images by key, kept for the run
    std::unordered_map<uint64_t, ComPtr<ID3D12PipelineState>> blit_psos_;
    Extension* ext_ = nullptr;
    // one frame capture: every draw in a text file, each target as the frame leaves it, the textures it read
    FILE* cap_ = nullptr;
    std::filesystem::path cap_dir_;
    // F3 captures kCaptureFrames frames in a row, each in its own folder under the press's time (2026-12-08: a menu
    // drawn on some frames only)
    static constexpr int kCaptureFrames = 8;
    int cap_left_ = 0, cap_n_ = 0;
    char cap_stamp_[32] = {};
    uint32_t cap_i_ = 0;
    uint32_t cap_rt_ = 0;
    std::unordered_set<uint32_t> cap_seen_;
    std::unordered_set<uint64_t> cap_sh_;
    struct CapTex {
        ComPtr<ID3D12Resource> res;
        DXGI_FORMAT fmt;
        uint32_t data;
        uint32_t w;
        uint32_t h;
    };
    std::vector<CapTex> cap_tex_;
    ComPtr<ID3D12Resource> lut_;
    D3D12_RESOURCE_STATES lut_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
    // SMAA: edges, blend weights and the blended frame at the frame's size, their RTVs, and its two lookups
    ComPtr<ID3D12Resource> smaa_[3];
    D3D12_RESOURCE_STATES smaa_state_[3] = {};
    uint32_t smaa_rtv_[3] = {UINT32_MAX, UINT32_MAX, UINT32_MAX};
    ComPtr<ID3D12Resource> smaa_lut_[2];
    uint32_t smaa_w_ = 0, smaa_h_ = 0;
    DXGI_FORMAT smaa_fmt_ = DXGI_FORMAT_UNKNOWN;
    bool smaa_failed_ = false;  // a pass did not compile: SMAA stays off this run
    // ambient occlusion: the occlusion and its blur across, their RTVs; how the scene's depth was last written
    ComPtr<ID3D12Resource> ao_[2];
    D3D12_RESOURCE_STATES ao_state_[2] = {};
    uint32_t ao_rtv_[2] = {UINT32_MAX, UINT32_MAX};
    HMONITOR hdr_mon_ = nullptr;
    bool hdr_display_ = false, hdr_want_ = false, hdr_out_ = false;
    float paper_nits_ = kDefaultPaperNits, peak_nits_ = kDefaultPeakNits;
    ComPtr<ID3D12Resource> out_[kOutTargets];
    D3D12_RESOURCE_STATES out_state_[kOutTargets] = {};
    uint32_t out_rtv_[kOutTargets] = {UINT32_MAX, UINT32_MAX};
    uint32_t out_w_ = 0, out_h_ = 0;
    uint32_t ao_w_ = 0, ao_h_ = 0;
    bool scene_w_buffer_ = false;
    float scene_w_scale_ = 0, scene_far_w_ = 0;
    bool scene_w_fixed_ = false;        // the range above is a fixed function draw's, since the last occlusion
    float scene_fog_[4] = {};          // the fog of the world's draws since the last occlusion: start, end, density, mode
    bool scene_program_fog_ = false;   // some of them fogged by their vertex program instead
    uint8_t ramp_[768] = {};
    bool ramp_dirty_ = false;
    bool gamma_ = false;
    Target* bound_rt_ = nullptr;
    Target* bound_ds_ = nullptr;
    // MSAA in pictures drawn off screen (a frame sized colour target never presented: Ghost Recon 2 builds its water
    // patch by patch in one, then lays it over the frame): every sample at the pixel's centre, so they rasterize as
    // with one sample. MSAA'd, the hairline cracks between patches caught samples, left clear, and lines ran along the
    // water's tile edges (user, 2026-11-21). The frame itself keeps its MSAA. Needs programmable sample positions
    ComPtr<ID3D12GraphicsCommandList1> cl1_;
    std::unordered_set<uint32_t> presented_;  // colour targets presented so far (by data address)
    bool centre_samples_ = false;             // set on the command list now
    void CentreSamples(uint32_t samples);  // 0: the default positions
    Target* draw_rt_ = nullptr;  // the draw's targets, the bound ones go when a texture's copy is drawn
    Target* draw_ds_ = nullptr;
    uint32_t guest_w_ = 640;
    uint32_t guest_h_ = 480;
    uint32_t bb_w_ = 0;
    uint32_t bb_h_ = 0;
    float scale_ = 1.0f;
    uint32_t msaa_ = 1;      // samples a pixel of the scene's targets
    uint32_t msaa_set_ = 0;  // app::Settings::msaa they came from
    // surfaces locked without a wait: copies in flight, the newest finished one goes to guest memory
    struct Late {
        ComPtr<ID3D12Resource> rb[kFrames];
        ComPtr<ID3D12Resource> down;
        D3D12_RESOURCE_STATES down_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
        uint64_t fence[kFrames] = {};
        uint64_t frame[kFrames] = {};
        uint64_t delivered = 0;
        uint32_t gw = 0;
        uint32_t gh = 0;
        uint32_t row_pitch = 0;
        uint32_t next = 0;
    };
    std::unordered_map<uint32_t, Late> late_;
    std::mutex late_lock_;                      // DeliverLate runs on the title's thread
    std::atomic<uint64_t> presents_seen_{0};    // presents_ for DeliverLate
    std::atomic<uint64_t> present_fence_[kFrames + 1] = {};  // by presents_, for WaitGpuFrame
    Assembled asm_;  // kept between draws for its buffers
    // visibility tests: an occlusion query per counted draw, summed into report memory once the GPU is done
    struct Query {
        uint32_t index;
        float samples_per_pixel;  // host samples one console pixel covers
    };
    struct Report {
        uint32_t va;
        std::vector<Query> queries;
        uint64_t fence;
    };
    ComPtr<ID3D12QueryHeap> query_heap_;
    ComPtr<ID3D12Resource> query_rb_;
    const uint64_t* query_counts_ = nullptr;
    uint32_t query_next_ = 0;
    std::vector<Query> counted_;  // since the last ClearReport
    std::deque<Report> reports_;
    bool tearing_ = false;
    uint64_t presents_ = 0;
    double fps_ = 0;
    std::chrono::steady_clock::time_point fps_t_ = std::chrono::steady_clock::now();
    uint64_t fps_n_ = 0;
};

bool D3D12Backend::Init(uint32_t width, uint32_t height) {
    g_reversed_depth = true;
    g_instance = this;
    guest_w_ = width;
    guest_h_ = height;
    HWND hwnd = static_cast<HWND>(app::Window());
    if (!CreateDevice()) return false;
    if (!CreateSwapChain(hwnd)) return false;
    CreateHeaps();
    CreateBackBufferViews();
    if (!CreateRootSignature()) return false;
    CreateFrames();
    CreateGammaLut();
    ImGui_ImplDX12_Init(dev_.Get(), kFrames, DXGI_FORMAT_B8G8R8A8_UNORM, ui_heap_.Get(),
                        ui_heap_->GetCPUDescriptorHandleForHeapStart(), ui_heap_->GetGPUDescriptorHandleForHeapStart());
    LoadSettings();
    LoadCaches();
    Begin();
    LOGI("d3d12: %ux%u guest, %ux%u window, render scale %.3f", width, height, bb_w_, bb_h_, scale_);
    return true;
}

void D3D12Backend::LogDebugMessages() {
    if (!info_queue_) return;
    UINT64 n = info_queue_->GetNumStoredMessages();
    for (UINT64 i = 0; i < n && logged_debug_ids_.size() < 200; i++) {
        SIZE_T size = 0;
        info_queue_->GetMessage(i, nullptr, &size);
        std::vector<uint8_t> buf(size);
        auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
        if (FAILED(info_queue_->GetMessage(i, m, &size))) continue;
        if (m->Severity > D3D12_MESSAGE_SEVERITY_WARNING) continue;
        if (logged_debug_ids_.insert(int(m->ID)).second)
            LOGR("d3d12 debug %s %d: %.*s", m->Severity <= D3D12_MESSAGE_SEVERITY_ERROR ? "error" : "warning",
                 int(m->ID), int(m->DescriptionByteLength), m->pDescription);
    }
    info_queue_->ClearStoredMessages();
}

bool D3D12Backend::CreateDevice() {
    if (GetEnvironmentVariableW(L"XBE_D3D12_DEBUG", nullptr, 0)) {
        ComPtr<ID3D12Debug> dbg;
        if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&dbg)))) dbg->EnableDebugLayer();
    }
    if (FAILED(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory_)))) return false;
    // dedicated GPU first on hybrid laptops
    ComPtr<IDXGIFactory6> f6;
    ComPtr<IDXGIAdapter1> adapter;
    if (SUCCEEDED(factory_.As(&f6))) {
        f6->EnumAdapterByGpuPreference(0, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&adapter));
    }
    if (FAILED(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_))) &&
        FAILED(D3D12CreateDevice((adapter = nullptr).Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&dev_)))) {
        LOGE("d3d12: no device");
        return false;
    }
    DXGI_ADAPTER_DESC1 ad{};
    if (adapter) adapter->GetDesc1(&ad);
    // the driver's version (NVIDIA's own number is the last five digits: 32.0.15.9649 is 596.49), for bug reports
    LARGE_INTEGER umd{};
    if (adapter && SUCCEEDED(adapter->CheckInterfaceSupport(__uuidof(IDXGIDevice), &umd)))
        LOGR("D3D12 adapter: %ls, driver %u.%u.%u.%u, %llu MB", ad.Description, unsigned(umd.QuadPart >> 48),
             unsigned(umd.QuadPart >> 32 & 0xFFFF), unsigned(umd.QuadPart >> 16 & 0xFFFF), unsigned(umd.QuadPart & 0xFFFF),
             (unsigned long long)(ad.DedicatedVideoMemory >> 20));
    else
        LOGR("D3D12 adapter: %ls", adapter ? ad.Description : L"default");
    {
        std::lock_guard<std::mutex> lock(g_vram_lock);
        if (adapter) adapter.As(&g_vram_adapter);
    }
    if (GetEnvironmentVariableW(L"XBE_D3D12_DEBUG", nullptr, 0)) dev_.As(&info_queue_);
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    dev_->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue_));
    ComPtr<IDXGIFactory5> f5;
    BOOL tear = FALSE;
    if (SUCCEEDED(factory_.As(&f5))) f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof(tear));
    tearing_ = tear;
    return true;
}

bool D3D12Backend::CreateSwapChain(HWND hwnd) {
    RECT rc;
    GetClientRect(hwnd, &rc);
    bb_w_ = std::max<LONG>(rc.right - rc.left, 1);
    bb_h_ = std::max<LONG>(rc.bottom - rc.top, 1);
    DXGI_SWAP_CHAIN_DESC1 sd{};
    sd.Width = bb_w_;
    sd.Height = bb_h_;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = kFrames;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    ComPtr<IDXGISwapChain1> sc1;
    if (FAILED(factory_->CreateSwapChainForHwnd(queue_.Get(), hwnd, &sd, nullptr, nullptr, &sc1))) {
        LOGE("d3d12: no swap chain");
        return false;
    }
    factory_->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER);
    sc1.As(&swap_);
    return true;
}

uint32_t D3D12Backend::CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE t, uint32_t n, bool visible,
                                  ComPtr<ID3D12DescriptorHeap>& out) {
    D3D12_DESCRIPTOR_HEAP_DESC hd{};
    hd.Type = t;
    hd.NumDescriptors = n;
    hd.Flags = visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    dev_->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&out));
    return dev_->GetDescriptorHandleIncrementSize(t);
}

void D3D12Backend::CreateBackBufferViews() {
    for (int i = 0; i < kFrames; i++) {
        swap_->GetBuffer(i, IID_PPV_ARGS(&bb_[i]));
        dev_->CreateRenderTargetView(bb_[i].Get(), nullptr, Cpu(rtv_heap_.Get(), kRtvCount + i, rtv_inc_));
    }
}

void D3D12Backend::CreateHeaps() {
    srv_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kSrvCount, true, srv_heap_);
    smp_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerCount, true, smp_heap_);
    rtv_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kRtvCount + kFrames, false, rtv_heap_);
    dsv_inc_ = CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_DSV, kDsvCount, false, dsv_heap_);
    CreateHeap(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true, ui_heap_);
    for (uint32_t i = kRtvCount; i-- > 0;) free_rtv_.push_back(i);
    for (uint32_t i = kDsvCount; i-- > 0;) free_dsv_.push_back(i);
}

bool D3D12Backend::CreateRootSignature() {
    D3D12_DESCRIPTOR_RANGE ranges[2] = {};
    ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    ranges[0].NumDescriptors = 4;
    ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    ranges[1].NumDescriptors = 4;
    D3D12_ROOT_PARAMETER params[4] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor.ShaderRegister = 0;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[1].Descriptor.ShaderRegister = 1;
    for (int i = 0; i < 2; i++) {
        params[2 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2 + i].DescriptorTable.NumDescriptorRanges = 1;
        params[2 + i].DescriptorTable.pDescriptorRanges = &ranges[i];
        params[2 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd{};
    rsd.NumParameters = 4;
    rsd.pParameters = params;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ComPtr<ID3DBlob> rs;
    ComPtr<ID3DBlob> err;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &rs, &err))) return false;
    dev_->CreateRootSignature(0, rs->GetBufferPointer(), rs->GetBufferSize(), IID_PPV_ARGS(&root_));
    return true;
}

void D3D12Backend::CreateFrames() {
    for (auto& f : frames_) {
        dev_->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&f.alloc));
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
        D3D12_RESOURCE_DESC bd = BufferDesc(kUploadSize);
        dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                      IID_PPV_ARGS(&f.upload));
        f.upload->Map(0, nullptr, reinterpret_cast<void**>(&f.map));
    }
    dev_->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence_));
    event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    dev_->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, frames_[0].alloc.Get(), nullptr, IID_PPV_ARGS(&cl_));
    D3D12_FEATURE_DATA_D3D12_OPTIONS2 o2{};
    if (SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS2, &o2, sizeof(o2))) &&
        o2.ProgrammableSamplePositionsTier != D3D12_PROGRAMMABLE_SAMPLE_POSITIONS_TIER_NOT_SUPPORTED)
        cl_.As(&cl1_);
    LOGR("d3d12: programmable sample positions %s", cl1_ ? "yes (off screen MSAA at pixel centres)" : "no");
}

void D3D12Backend::CentreSamples(uint32_t samples) {
    bool on = samples > 1;
    if (!cl1_ || on == centre_samples_) return;
    centre_samples_ = on;
    if (!on) {
        cl1_->SetSamplePositions(0, 0, nullptr);
        return;
    }
    D3D12_SAMPLE_POSITION p[16] = {};
    cl1_->SetSamplePositions(std::min(samples, 16u), 1, p);
}

// gamma ramp as a 256 x 1 lookup
void D3D12Backend::CreateGammaLut() {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_B8G8R8A8_UNORM, 256, 1);
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  IID_PPV_ARGS(&lut_));
}

void D3D12Backend::LoadSettings() {
    scale_ = app::RenderScale(guest_h_);
    // MSAA from the start (the device is made by now). Taken at the first present's ApplySettings, as a change, it
    // remade every target after that present: Rainbow Six 3's first loading screen, drawn once and then changed a few
    // columns a swap by the CPU, lost its picture and stayed black with MSAA on (user, 2026-12-09)
    msaa_set_ = app::Get().msaa;
    msaa_ = Samples(msaa_set_);
    texturedumper::Update();
    ext_ = g_extension.get();
    if (ext_) {
        ext_->Settings();
        ext_->Reset(*this);
    }
}

void D3D12Backend::Begin() {
    ID3D12DescriptorHeap* heaps[] = {srv_heap_.Get(), smp_heap_.Get()};
    cl_->SetDescriptorHeaps(2, heaps);
    cl_->SetGraphicsRootSignature(root_.Get());
    bound_rt_ = bound_ds_ = nullptr;
    binds_ = {};
    centre_samples_ = false;  // a reset command list has the default positions
}

void D3D12Backend::Submit(bool wait) {
    last_vsc_gpu_ = 0;
    last_dc_gpu_ = 0;
    cl_->Close();
    ID3D12CommandList* lists[] = {cl_.Get()};
    queue_->ExecuteCommandLists(1, lists);
    queue_->Signal(fence_.Get(), ++fence_value_);
    Frame& f = CurrentFrame();
    f.fence = fence_value_;
    if (wait) {
        WaitFence(fence_value_);
        f.alloc->Reset();
        f.garbage.clear();
        f.used = 0;
        f.srv = 0;
        view_sets_.clear();
        cl_->Reset(f.alloc.Get(), nullptr);
        Begin();
    }
}

// the GPU is idle after it: every report asked for so far is written, as a title waiting on one expects
void D3D12Backend::Flush() {
    Submit(true);
    DeliverReports();
}

void D3D12Backend::WaitFence(uint64_t value) {
    fence_->SetEventOnCompletion(value, event_);
    WaitForSingleObject(event_, INFINITE);
}

void D3D12Backend::SetFullViewport(uint32_t w, uint32_t h) {
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    D3D12_RECT scissor{0, 0, LONG(w), LONG(h)};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &scissor);
    binds_ = {};
}

// one w x h colour target for a Blit, the draw's bound targets forgotten
void D3D12Backend::SetBlitTarget(D3D12_CPU_DESCRIPTOR_HANDLE rtv, uint32_t w, uint32_t h) {
    cl_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    SetFullViewport(w, h);
}

D3D12Backend::Alloc D3D12Backend::Upload(uint64_t size, uint64_t align) {
    Frame& f = CurrentFrame();
    g_perf.upload += size;
    uint64_t o = (f.used + align - 1) & ~(align - 1);
    if (o + size <= kUploadSize) {
        f.used = o + size;
        return {f.upload.Get(), o, f.map + o, f.upload->GetGPUVirtualAddress() + o};
    }
    // too big for the ring: a buffer of its own, released with the frame
    g_perf.overflow++;
    ComPtr<ID3D12Resource> r;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_UPLOAD};
    constexpr uint64_t kOwnAlign = 0x10000;  // a committed buffer's size granularity
    D3D12_RESOURCE_DESC bd = BufferDesc((size + kOwnAlign - 1) & ~(kOwnAlign - 1));
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                  IID_PPV_ARGS(&r));
    uint8_t* p = nullptr;
    r->Map(0, nullptr, reinterpret_cast<void**>(&p));
    f.garbage.push_back(r);
    return {r.Get(), 0, p, r->GetGPUVirtualAddress()};
}

uint32_t D3D12Backend::AllocSrvSlots(uint32_t n) {
    Frame& f = CurrentFrame();
    const uint32_t per = kSrvCount / kFrames;
    if (f.srv + n > per) {
        LOG_FIRST(4, "d3d12: descriptor ring wrapped within a frame");
        f.srv = 0;
        view_sets_.clear();
    }
    uint32_t i = uint32_t(frame_ % kFrames) * per + f.srv;
    f.srv += n;
    return i;
}

void D3D12Backend::Transition(ID3D12Resource* r, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES want) {
    if (cur == want) return;
    D3D12_RESOURCE_BARRIER b{};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur;
    b.Transition.StateAfter = want;
    cl_->ResourceBarrier(1, &b);
    cur = want;
}

// a resized target gives back its view and its resources
void D3D12Backend::ReleaseTarget(std::unordered_map<uint64_t, Target>::iterator it) {
    if (bound_rt_ == &it->second || bound_ds_ == &it->second) bound_rt_ = bound_ds_ = nullptr;
    (it->second.depth ? free_dsv_ : free_rtv_).push_back(it->second.view);
    CurrentFrame().garbage.push_back(it->second.res);
    if (it->second.fb) CurrentFrame().garbage.push_back(it->second.fb);
    if (it->second.one) CurrentFrame().garbage.push_back(it->second.one);
    if (it->second.one_view != UINT32_MAX) free_dsv_.push_back(it->second.one_view);
    targets_.erase(it);
}

// the host texture of a new target, at render scale or the extension's
bool D3D12Backend::CreateTargetResource(Target& t, const Surface& s) {
    float sc = scale_;
    if (ext_) ext_->MakeTarget(s, t.depth, t.gw, t.gh, sc, t.fmt);
    t.w = std::max(1u, uint32_t(std::lround(t.gw * sc)));
    t.h = std::max(1u, uint32_t(std::lround(t.gh * sc)));
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_UNKNOWN, t.w, t.h);
    // MSAA: the scene, its depth and the colour surfaces drawn with that depth (the back buffer's size); the
    // game's own maps and smaller surfaces keep one sample
    bool screen = !ext_ && t.gw == guest_w_ && t.gh == guest_h_;
    t.samples = screen ? msaa_ : 1;
    td.SampleDesc.Count = t.samples;
    D3D12_CLEAR_VALUE cv{};
    if (t.depth) {
        td.Format = kDepthTypeless;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        cv.Format = kDepthFormat;
        cv.DepthStencil.Depth = kDepthFar;
        t.state = D3D12_RESOURCE_STATE_DEPTH_WRITE;
    } else {
        td.Format = t.fmt;
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        cv.Format = td.Format;
        t.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
    }
    return SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, t.state, &cv,
                                                   IID_PPV_ARGS(&t.res)));
}

// a view from the free pool, cleared; false when the pool is empty
bool D3D12Backend::CreateTargetView(Target& t) {
    auto& pool = t.depth ? free_dsv_ : free_rtv_;
    if (pool.empty()) return false;
    t.view = pool.back();
    pool.pop_back();
    if (t.depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = kDepthFormat;
        dv.ViewDimension = t.samples > 1 ? D3D12_DSV_DIMENSION_TEXTURE2DMS : D3D12_DSV_DIMENSION_TEXTURE2D;
        dev_->CreateDepthStencilView(t.res.Get(), &dv, Cpu(dsv_heap_.Get(), t.view, dsv_inc_));
        cl_->ClearDepthStencilView(Cpu(dsv_heap_.Get(), t.view, dsv_inc_),
                                   D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, kDepthFar, 0, 0, nullptr);
    } else {
        dev_->CreateRenderTargetView(t.res.Get(), nullptr, Cpu(rtv_heap_.Get(), t.view, rtv_inc_));
        float black[4] = {0, 0, 0, 0};
        cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), black, 0, nullptr);
    }
    return true;
}

// targets_ key of a surface's colour or depth target
uint64_t TargetMapKey(uint32_t data, bool depth) { return uint64_t(data) << 1 | (depth ? 1 : 0); }

// a smaller depth surface's console size, above the address bits
constexpr int kKeyWidthShift = 34;
constexpr int kKeyHeightShift = 48;

// a smaller depth surface laid on the depth buffer's memory is a target of its own
// and so is a smaller colour surface: a title that uses one address at two sizes in a frame (Ghost Recon 2: its water
// target 640x480 and its colour remap table 256x256 at 0x83459000) had both targets dropped and made again twice a
// frame, and the water drawn into a fresh one each frame flickered (user, 2026-11-19)
uint64_t D3D12Backend::SizedTargetKey(uint32_t data, bool depth, uint32_t gw, uint32_t gh) const {
    uint64_t key = TargetMapKey(data, depth);
    bool smaller = gw != guest_w_ || gh != guest_h_;
    if (!smaller) return key;
    return key | uint64_t(gw) << kKeyWidthShift | uint64_t(gh) << kKeyHeightShift;
}

// alt: the extension's bits of the key
D3D12Backend::TargetSlot D3D12Backend::FindTargetSlot(const Surface& s, bool depth, uint64_t alt) {
    TargetSlot slot;
    slot.data = mem::VirtualFromPhysical(s.data);
    SurfaceSize(s, slot.gw, slot.gh);
    slot.key = SizedTargetKey(slot.data, depth, slot.gw, slot.gh) | alt;
    slot.it = targets_.find(slot.key);
    slot.sized = slot.it != targets_.end() && slot.it->second.gw == slot.gw && slot.it->second.gh == slot.gh;
    return slot;
}

// the surface's target at its size, null when there is none
Target* D3D12Backend::FindTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint64_t alt = 0;
    if (ext_ && !ext_->TargetKey(s, depth, alt)) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth, alt);
    if (!slot.sized) return nullptr;
    UpdateTargetUsed(slot.data);
    return &slot.it->second;
}

// the surface's target, made again at its size when that changed
Target* D3D12Backend::EnsureTarget(const Surface& s, bool depth) {
    if (!s.header) return nullptr;
    uint64_t alt = 0;
    if (ext_ && !ext_->TargetKey(s, depth, alt)) return nullptr;
    TargetSlot slot = FindTargetSlot(s, depth, alt);
    UpdateTargetUsed(slot.data);
    if (slot.sized) return &slot.it->second;
    if (slot.it != targets_.end()) ReleaseTarget(slot.it);
    Target t;
    t.depth = depth;
    t.gw = slot.gw;
    t.gh = slot.gh;
    if (!CreateTargetResource(t, s)) return nullptr;
    g_perf.targets++;
    // an empty pool drops the new resource with t
    if (!CreateTargetView(t)) return nullptr;
    LOG_FIRST(40, "d3d12: target %08X%s %ux%u made %ux%u (scale %.2f)", slot.data, depth ? " depth" : "", slot.gw, slot.gh,
              t.w, t.h, scale_);
    t.data = slot.data;
    t.bytes = GuestPitch(slot.gw) * slot.gh;
    if (depth) t.bytes = slot.gw * slot.gh * 4;
    t.epoch = DirtyEpoch(slot.data);
    t.sig = MemSig(slot.data, t.bytes);
    auto& ref = targets_[slot.key] = std::move(t);
    return &ref;
}

void D3D12Backend::UpdateTargetUsed(uint32_t data) {
    for (const UsedTarget& u : recent_used_) {
        if (u.data == data && u.frame == frame_) return;
    }
    target_used_[data] = frame_;
    recent_used_[recent_used_next_++ % recent_used_.size()] = {data, frame_};
}

bool D3D12Backend::BindTargets(const State& s) {
    Target* rt = EnsureTarget(s.rt, false);
    Target* ds = s.rs[kRsZEnable] || s.rs[kRsStencilEnable] ? EnsureTarget(s.zs, true) : nullptr;
    if (rt && ds && (rt->w != ds->w || rt->h != ds->h || rt->samples != ds->samples)) ds = nullptr;
    if (!rt && !ds) return false;
    if (rt) {
        if (LatchCpuWrite(*rt) || rt->cpu) UploadTarget(*rt, s.rt);  // CPU pixels (read as a texture) under the draw
        Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        rt->drawn = true;
        rt->one_fresh = false;
        rt->writes++;
        rt->cpu = false;
    }
    if (ds) {
        Transition(ds->res.Get(), ds->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        ds->drawn = true;
        ds->one_fresh = false;
        ds->writes++;
    }
    if (rt != bound_rt_ || ds != bound_ds_) {
        D3D12_CPU_DESCRIPTOR_HANDLE rh = rt ? Cpu(rtv_heap_.Get(), rt->view, rtv_inc_) : D3D12_CPU_DESCRIPTOR_HANDLE{};
        D3D12_CPU_DESCRIPTOR_HANDLE dh = ds ? Cpu(dsv_heap_.Get(), ds->view, dsv_inc_) : D3D12_CPU_DESCRIPTOR_HANDLE{};
        cl_->OMSetRenderTargets(rt ? 1 : 0, rt ? &rh : nullptr, FALSE, ds ? &dh : nullptr);
        bound_rt_ = rt;
        bound_ds_ = ds;
    }
    return true;
}

constexpr uint64_t kDepthCopyKey = ~0ull;  // DepthCopy's pipelines in blit_psos_, less the sample counts

// a multisampled depth buffer's first sample as depth: its one sample copy
const char* kDepthMsHlsl = R"(
Texture2DMS<float> img : register(t0);
float4 vs(uint id : SV_VertexID) : SV_Position {
    float2 t = float2((id << 1) & 2, id & 2);
    return float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
}
float psmain(float4 p : SV_Position) : SV_Depth { return img.Load(int2(p.xy), 0); }
)";

ID3D12PipelineState* D3D12Backend::EnsureDepthCopyPipeline() { return EnsureDepthPipeline(1, 1); }

// depth drawn as depth from a src_samples buffer into a dst_samples one, kept in blit_psos_: writes depth only,
// always passing; null when it can't be made
ID3D12PipelineState* D3D12Backend::EnsureDepthPipeline(uint32_t src_samples, uint32_t dst_samples) {
    auto& pso = blit_psos_[kDepthCopyKey - (src_samples > 1 ? 16 : 0) - dst_samples];
    if (pso) return pso.Get();
    uint64_t h;
    const char* hlsl = src_samples > 1 ? kDepthMsHlsl : kDepthHlsl;
    ID3DBlob* vs = Compile(hlsl, "vs", "vs_5_0", h);
    ID3DBlob* ps = Compile(hlsl, "psmain", "ps_5_0", h);
    if (!vs || !ps) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC p{};
    p.pRootSignature = root_.Get();
    p.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    p.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    p.SampleMask = UINT_MAX;
    p.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    p.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    p.RasterizerState.DepthClipEnable = TRUE;
    p.DepthStencilState.DepthEnable = TRUE;
    p.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ALL;
    p.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_ALWAYS;
    p.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    p.DSVFormat = kDepthFormat;
    p.SampleDesc.Count = dst_samples;
    if (FAILED(dev_->CreateGraphicsPipelineState(&p, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso.Get();
}

// the sample count the adapter has for the scene's formats, the one asked for or the next under it
uint32_t D3D12Backend::Samples(uint32_t want) {
    uint32_t n = std::clamp(want, 1u, 8u);
    auto has = [&](DXGI_FORMAT f) {
        D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q{f, n};
        return SUCCEEDED(dev_->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof(q))) &&
               q.NumQualityLevels;
    };
    while (n > 1 && !(has(kBgra) && has(kDepthFormat))) n--;
    if (want > 1) LOGR("d3d12: MSAA %ux (asked %u)", n, want);
    return n;
}

// the one sample copy of a multisampled target, made with a view of its own for depth; false when it can't be
bool D3D12Backend::EnsureSingle(Target& t) {
    if (t.one) return true;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = t.res->GetDesc();
    td.SampleDesc.Count = 1;
    td.Alignment = 0;  // a multisampled resource's 4 MB alignment is not one a single sample one may have
    td.Flags = t.depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE;
    if (t.depth && t.one_view == UINT32_MAX) {
        if (free_dsv_.empty()) return false;
        t.one_view = free_dsv_.back();
        free_dsv_.pop_back();
    }
    t.one_state = t.depth ? D3D12_RESOURCE_STATE_DEPTH_WRITE : D3D12_RESOURCE_STATE_RESOLVE_DEST;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, t.one_state, nullptr,
                                             IID_PPV_ARGS(&t.one)))) {
        return false;
    }
    if (t.depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dv{};
        dv.Format = kDepthFormat;
        dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        dev_->CreateDepthStencilView(t.one.Get(), &dv, Cpu(dsv_heap_.Get(), t.one_view, dsv_inc_));
    }
    t.one_fresh = false;
    t.writes++;
    return true;
}

// Every read of a target goes through here: a multisampled one is resolved to its one sample copy once drawn
// since, colour by the hardware, depth by drawing its first sample; null when that can't be made
ID3D12Resource* D3D12Backend::Single(Target& t, D3D12_RESOURCE_STATES want) {
    if (t.samples <= 1) {
        Transition(t.res.Get(), t.state, want);
        return t.res.Get();
    }
    if (!EnsureSingle(t)) return nullptr;
    if (!t.one_fresh) {
        if (t.depth) {
            ID3D12PipelineState* pso = EnsureDepthPipeline(t.samples, 1);
            if (!pso) return nullptr;
            Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            Transition(t.one.Get(), t.one_state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
            D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), t.one_view, dsv_inc_);
            cl_->OMSetRenderTargets(0, nullptr, FALSE, &dh);
            SetFullViewport(t.w, t.h);
            uint32_t slot = AllocSrvSlots(1);
            D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
            sv.Format = kDepthRead;
            sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
            sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            dev_->CreateShaderResourceView(t.res.Get(), &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
            Alloc cb = Upload(256, 256);
            DrawFullScreen(pso, cb.gpu, slot);
            bound_rt_ = bound_ds_ = nullptr;
        } else {
            Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RESOLVE_SOURCE);
            Transition(t.one.Get(), t.one_state, D3D12_RESOURCE_STATE_RESOLVE_DEST);
            cl_->ResolveSubresource(t.one.Get(), 0, t.res.Get(), 0, t.fmt);
        }
        t.one_fresh = true;
    }
    Transition(t.one.Get(), t.one_state, want);
    return t.one.Get();
}

// src's depth drawn into dst's depth buffer
void D3D12Backend::DrawDepthCopy(Target& src, Target& dst, ID3D12PipelineState* pso) {
    if (cap_) fprintf(cap_, "%04u depth copy %08X to %08X\n", cap_i_++, src.data, dst.data);
    ID3D12Resource* src_res = Single(src, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (!src_res) return;
    if (dst.samples > 1) pso = EnsureDepthPipeline(1, dst.samples);
    if (!pso) return;
    Transition(dst.res.Get(), dst.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    D3D12_CPU_DESCRIPTOR_HANDLE dh = Cpu(dsv_heap_.Get(), dst.view, dsv_inc_);
    cl_->OMSetRenderTargets(0, nullptr, FALSE, &dh);
    SetFullViewport(dst.w, dst.h);
    uint32_t slot = AllocSrvSlots(1);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = kDepthRead;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(src_res, &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    Alloc cb = Upload(256, 256);
    DrawFullScreen(pso, cb.gpu, slot);
    dst.drawn = true;
    dst.one_fresh = false;
    dst.writes++;
    bound_rt_ = bound_ds_ = nullptr;
}

// a depth buffer drawn as colour into another depth buffer's memory: copied as depth
bool D3D12Backend::DepthCopy(const State& s) {
    TextureDesc d;
    if (!s.rt.header || !s.textures[0] || !Describe(s.textures[0], d) || Format(d.format).depth || d.cube ||
        d.depth != 1) {
        return false;
    }
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(s.rt, gw, gh);
    auto di = targets_.find(SizedTargetKey(mem::VirtualFromPhysical(s.rt.data), true, gw, gh));
    auto si = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
    if (di == targets_.end() || si == targets_.end() || di == si) return false;
    Target& dst = di->second;
    Target& src = si->second;
    ID3D12PipelineState* pso = EnsureDepthCopyPipeline();
    if (!pso) return false;
    DrawDepthCopy(src, dst, pso);
    return true;
}

// the pixels the CPU changed since the last Sync, opaque, the rest 0; t.read takes them
std::vector<uint8_t> LatchCpuChanges(Target& t) {
    std::vector<uint8_t> px(t.read.size(), 0);
    uint32_t guest_pitch = GuestPitch(t.gw);
    const uint8_t* guest = static_cast<const uint8_t*>(kernel::HostPtr(t.data));
    for (uint32_t y = 0; y < t.gh; y++) {
        for (uint32_t x = 0; x < t.gw; x++) {
            const uint8_t* c = guest + size_t(y) * guest_pitch + x * 4;
            size_t i = (size_t(y) * t.gw + x) * 4;
            if (!std::memcmp(c, &t.read[i], 4)) continue;
            std::memcpy(&t.read[i], c, 4);
            std::memcpy(&px[i], c, 3);
            px[i + 3] = 255;
        }
    }
    return px;
}

// BGRA pixels into a new w x h texture, left as a shader resource
ComPtr<ID3D12Resource> D3D12Backend::CreatePixelTexture(const std::vector<uint8_t>& px, uint32_t pitch, uint32_t w,
                                                        uint32_t h) {
    ComPtr<ID3D12Resource> tex;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_B8G8R8A8_UNORM, w, h);
    dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  IID_PPV_ARGS(&tex));
    uint32_t row = UploadPitch(w * 4);
    Alloc a = Upload(uint64_t(row) * h, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    for (uint32_t y = 0; y < h; y++) std::memcpy(a.cpu + size_t(y) * row, &px[size_t(y) * pitch], w * 4);
    D3D12_TEXTURE_COPY_LOCATION dst{tex.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION src{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    src.PlacedFootprint.Offset = a.off;
    src.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, w, h, 1, row};
    cl_->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(tex.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return tex;
}

// CPU pixels of a color surface into its host target, scaled
void D3D12Backend::UploadTarget(Target& t, const Surface& s) {
    g_perf.rtups++;
    TextureDesc d;
    if (!Describe(s.header, d) || Format(d.format).depth) return;
    std::vector<uint8_t> px;
    uint32_t pitch;
    // after a Sync only the pixels the CPU changed go over the picture, which stays at render scale
    bool over = !t.drawn && d.width == t.gw && d.height == t.gh && t.read.size() == size_t(t.gw) * t.gh * 4;
    if (over) {
        LOG_FIRST(4, "d3d12: CPU pixels drawn over target %08X", t.data);
        pitch = t.gw * 4;
        px = LatchCpuChanges(t);
    } else {
        DecodeLevel(d, 0, 0, static_cast<const uint8_t*>(kernel::HostPtr(d.data)), nullptr, px, pitch);
    }
    ComPtr<ID3D12Resource> tex = CreatePixelTexture(px, pitch, d.width, d.height);
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    SetBlitTarget(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), t.w, t.h);
    float uv[4] = {0, 0, 1, 1};
    float mul = 1 / t.range;
    Blit(tex.Get(), kBgra, uv, {.alpha = true, .mul = mul, .rtv = t.fmt, .over = over, .samples = t.samples});
    t.one_fresh = false;
    t.writes++;
    CurrentFrame().garbage.push_back(tex);
    t.epoch = DirtyEpoch(t.data);
    t.sig = MemSig(t.data, t.bytes);
}

// samplers_ key of the full screen passes' samplers, apart from the stage samplers' hashed keys
constexpr uint64_t kBlitSamplerKey = 0xB117;

// four clamp samplers: linear at slot 0, point at slots 1 to 3
uint32_t D3D12Backend::EnsureBlitSamplers() {
    uint64_t key = kBlitSamplerKey;
    auto it = samplers_.find(key);
    uint32_t si;
    if (it == samplers_.end()) {
        if (smp_used_ + 4 > kSamplerCount) {
            samplers_.clear();
            smp_used_ = 0;
        }
        si = smp_used_;
        smp_used_ += 4;
        for (int i = 0; i < 4; i++) {
            D3D12_SAMPLER_DESC sd{};
            sd.Filter = i == 0 ? D3D12_FILTER_MIN_MAG_MIP_LINEAR : D3D12_FILTER_MIN_MAG_MIP_POINT;
            sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
            sd.MaxLOD = D3D12_FLOAT32_MAX;
            dev_->CreateSampler(&sd, Cpu(smp_heap_.Get(), si + i, smp_inc_));
        }
        samplers_[key] = si;
    } else {
        si = it->second;
    }
    return si;
}

// the full screen triangle: cb at b0 and b1, views at srv_slot; without a sampler slot EnsureBlitSamplers gives it
void D3D12Backend::DrawFullScreen(ID3D12PipelineState* pso, D3D12_GPU_VIRTUAL_ADDRESS cb, uint32_t srv_slot,
                                  std::optional<uint32_t> sampler_slot) {
    binds_ = {};
    cl_->SetPipelineState(pso);
    cl_->SetGraphicsRootConstantBufferView(0, cb);
    cl_->SetGraphicsRootConstantBufferView(1, cb);
    cl_->SetGraphicsRootDescriptorTable(2, Gpu(srv_heap_.Get(), srv_slot, srv_inc_));
    // without a slot the passes take the blit samplers, looked up at this point as they always were
    uint32_t si = sampler_slot ? *sampler_slot : EnsureBlitSamplers();
    cl_->SetGraphicsRootDescriptorTable(3, Gpu(smp_heap_.Get(), si, smp_inc_));
    cl_->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl_->DrawInstanced(3, 1, 0, 0);
}

void D3D12Backend::Blit(ID3D12Resource* src, DXGI_FORMAT fmt, const float uvrect[4], const BlitOptions& o) {
    uint32_t slot = AllocSrvSlots(2);
    D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
    sv.Format = fmt;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    dev_->CreateShaderResourceView(src, &sv, Cpu(srv_heap_.Get(), slot, srv_inc_));
    sv.Format = kBgra;
    dev_->CreateShaderResourceView(lut_.Get(), &sv, Cpu(srv_heap_.Get(), slot + 1, srv_inc_));
    uint32_t si = EnsureBlitSamplers();
    Alloc cb = Upload(256, 256);
    float c[8] = {uvrect[0], uvrect[1], uvrect[2], uvrect[3],
                  o.gamma ? 1.0f : 0.0f, o.alpha ? 1.0f : 0.0f, float(o.taps), o.mul};
    std::memcpy(cb.cpu, c, sizeof(c));
    DrawFullScreen(EnsureBlitPipeline(o.rtv, o.over, o.samples), cb.gpu, slot, si);
}

// The disk caches (first use stutter: a new shader took ~20 ms to compile and its pipeline ~15 ms to build, mid frame;
// user, 2026-11-16). cache\shaders.bin: a header, then (hash, size, bytecode) records, all read into blobs_ here, each
// new compile appended. cache\pipelines.bin: the driver's pipeline library, which rebuilds nothing it holds; a new
// driver or GPU refuses it and it starts empty.
constexpr uint32_t kShaderCacheMagic = 0x31435358;  // "XSC1"
constexpr uint32_t kShaderCacheVersion = 1;         // bumped with the compile flags or the hashing
void D3D12Backend::LoadCaches() {
    namespace fs = std::filesystem;
    fs::path dir = app::ExeDir() / "cache";
    std::error_code ec;
    fs::create_directories(dir, ec);
    fs::path shaders = dir / "shaders.bin";
    uint32_t loaded = 0;
    bool fresh = true;
    if (FILE* f = _wfopen(shaders.c_str(), L"rb")) {
        uint32_t head[2] = {};
        if (std::fread(head, 4, 2, f) == 2 && head[0] == kShaderCacheMagic && head[1] == kShaderCacheVersion) {
            fresh = false;
            for (;;) {
                uint64_t hash = 0;
                uint32_t size = 0;
                if (std::fread(&hash, 8, 1, f) != 1 || std::fread(&size, 4, 1, f) != 1 || !size || size > (64u << 20)) break;
                ComPtr<ID3DBlob> blob;
                if (FAILED(D3DCreateBlob(size, &blob)) || std::fread(blob->GetBufferPointer(), 1, size, f) != size) break;
                blobs_[hash] = blob;
                loaded++;
            }
        }
        std::fclose(f);
    }
    shader_cache_ = _wfopen(shaders.c_str(), fresh ? L"wb" : L"ab");
    if (shader_cache_ && fresh) {
        uint32_t head[2] = {kShaderCacheMagic, kShaderCacheVersion};
        std::fwrite(head, 4, 2, shader_cache_);
        std::fflush(shader_cache_);
    }
    ComPtr<ID3D12Device1> d1;
    if (SUCCEEDED(dev_.As(&d1))) {
        if (FILE* f = _wfopen((dir / "pipelines.bin").c_str(), L"rb")) {
            std::fseek(f, 0, SEEK_END);
            long n = std::ftell(f);
            std::fseek(f, 0, SEEK_SET);
            if (n > 0) {
                pso_lib_blob_.resize(size_t(n));
                if (std::fread(pso_lib_blob_.data(), 1, pso_lib_blob_.size(), f) != pso_lib_blob_.size()) pso_lib_blob_.clear();
            }
            std::fclose(f);
        }
        HRESULT hr = pso_lib_blob_.empty() ? E_FAIL
                                           : d1->CreatePipelineLibrary(pso_lib_blob_.data(), pso_lib_blob_.size(),
                                                                       IID_PPV_ARGS(&pso_lib_));
        if (FAILED(hr)) {
            if (!pso_lib_blob_.empty()) LOGR("d3d12: pipeline cache not taken (0x%08lX): a new driver or GPU, started again", static_cast<unsigned long>(hr));
            pso_lib_blob_.clear();
            d1->CreatePipelineLibrary(nullptr, 0, IID_PPV_ARGS(&pso_lib_));
        }
    }
    LOGR("d3d12: shader cache %u shaders, pipeline cache %zu KB%s", loaded, pso_lib_blob_.size() / 1024,
         pso_lib_ ? "" : " (no pipeline library on this device)");
    pso_lib_saved_ = std::chrono::steady_clock::now();
    StartWorkers();
    // the pipelines drawn before: their keys (header: magic, version, the key's size), then the file kept open to add to
    std::vector<PsoKey> keys;
    fs::path keys_path = dir / "pipeline_keys.bin";
    const uint32_t keys_head[3] = {0x59454B50u, 1, uint32_t(sizeof(PsoKey))};  // "PKEY"
    bool keys_fresh = true;
    if (FILE* f = _wfopen(keys_path.c_str(), L"rb")) {
        uint32_t head[3] = {};
        if (std::fread(head, 4, 3, f) == 3 && !std::memcmp(head, keys_head, sizeof head)) {
            keys_fresh = false;
            PsoKey k;
            while (std::fread(&k, sizeof k, 1, f) == 1)
                if (pso_keys_known_.insert(Hash(&k, sizeof k)).second) keys.push_back(k);
        }
        std::fclose(f);
    }
    pso_keys_ = _wfopen(keys_path.c_str(), keys_fresh ? L"wb" : L"ab");
    if (pso_keys_ && keys_fresh) std::fwrite(keys_head, 4, 3, pso_keys_), std::fflush(pso_keys_);
    WarmPipelines(std::move(keys));
}

// the pipeline library to disk 10 seconds after the last new pipeline went in (now: at once, and waited for).
// The library is ~30 MB after a few missions: serialized here, written by a thread of its own (written here, a 40-70 ms
// frame every 10 s late in a mission: user, 2026-12-13); one write at a time
void D3D12Backend::SaveCaches(bool now) {
    static std::atomic<bool> writing{false};
    if (!pso_lib_ || !pso_lib_dirty_) return;
    auto t = std::chrono::steady_clock::now();
    // 10 s after the last new pipeline (a run of new ones saved once, not every 10 s through it; SCDA's)
    if (!now && (t - pso_lib_stored_ < std::chrono::seconds(10) || writing)) return;
    while (writing) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    pso_lib_saved_ = t;
    pso_lib_dirty_ = false;
    std::vector<uint8_t> out;
    {
        std::lock_guard l(lib_lock_);
        out.resize(pso_lib_->GetSerializedSize());
        if (out.empty() || FAILED(pso_lib_->Serialize(out.data(), out.size()))) return;
    }
    double serialize_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
    static int told = 0;
    if (told++ < 8) LOGR("d3d12: pipeline cache %zu KB serialized in %.1f ms, written in the background", out.size() / 1024, serialize_ms);
    auto write = [](std::vector<uint8_t> data) {
        namespace fs = std::filesystem;
        fs::path dir = app::ExeDir() / "cache";
        fs::path tmp = dir / "pipelines.tmp";
        if (FILE* f = _wfopen(tmp.c_str(), L"wb")) {
            bool ok = std::fwrite(data.data(), 1, data.size(), f) == data.size();
            std::fclose(f);
            std::error_code ec;
            if (ok) fs::rename(tmp, dir / "pipelines.bin", ec);
        }
        writing = false;
    };
    writing = true;
    if (now) write(std::move(out));
    else std::thread(write, std::move(out)).detach();
}

ID3DBlob* D3D12Backend::Compile(const std::string& src, const char* entry, const char* profile, uint64_t& hash) {
    // one source can hold several entry points
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    hash = Hash(src.data(), src.size(), entry_seed);
    auto it = blobs_.find(hash);
    if (it != blobs_.end()) return it->second.Get();
    ComPtr<ID3DBlob> code;
    ComPtr<ID3DBlob> err;
    PerfScope perf_compile{g_perf.compile};
    HitchScope hitch_compile{g_hitch.compile};
    g_perf.shaders++;
    g_hitch.shaders++;
    HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, entry, profile,
                            D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
    if (FAILED(hr)) {
        LOGE("d3d12: %s compile failed: %s", profile, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
        LOGE("%s", src.c_str());
        blobs_[hash] = nullptr;
        return nullptr;
    }
    blobs_[hash] = code;
    CacheShader(hash, code.Get());
    return code.Get();
}

// a compiled shader appended to cache\shaders.bin, for the next start (LoadCaches)
void D3D12Backend::CacheShader(uint64_t hash, ID3DBlob* code) {
    if (!shader_cache_ || !code) return;
    uint32_t size = uint32_t(code->GetBufferSize());
    std::fwrite(&hash, 8, 1, shader_cache_);
    std::fwrite(&size, 4, 1, shader_cache_);
    std::fwrite(code->GetBufferPointer(), 1, size, shader_cache_);
    std::fflush(shader_cache_);
}

// Compiling and building in the background (first use stutter, after the disk caches: user, 2026-11-18). A draw's
// shaders and pipeline not made yet go to worker threads, and the draw is left out (its shader or pipeline null, as a
// failed one is) for the frame or two until they are; a first effect shows that late instead of the frame stopping.
// Results come back through the done maps, taken by the render thread as it next asks.
void D3D12Backend::StartWorkers() {
    unsigned n = std::max(1u, std::min(3u, std::thread::hardware_concurrency() / 4));
    for (unsigned i = 0; i < n; i++)
        std::thread([this] {
            for (;;) {
                std::function<void()> job;
                {
                    std::unique_lock l(async_lock_);
                    async_wake_.wait(l, [this] { return !async_jobs_.empty(); });
                    job = std::move(async_jobs_.front());
                    async_jobs_.pop_front();
                }
                job();
            }
        }).detach();
    // threads of their own for the draws' pipelines (a few ms each): behind the shader compiles (30-170 ms each) they
    // waited up to 100 ms for a worker (measured 2026-12-15); more than one: at a level's start ~60 queued on one, and a
    // piece waited 81 ms for its pipeline behind them (Black Arrow, 2026-12-15)
    unsigned np = std::max(1u, std::min(4u, std::thread::hardware_concurrency() / 4));
    for (unsigned i = 0; i < np; i++)
    std::thread([this] {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock l(async_lock_);
                pipe_wake_.wait(l, [this] { return !pipe_jobs_.empty(); });
                job = std::move(pipe_jobs_.front());
                pipe_jobs_.pop_front();
            }
            job();
        }
    }).detach();
    // and one for the general shaders' first compiles (~450 ms each, once per PC): behind them in the workers' queue the
    // draws' own shaders waited, a 326 ms frame at night vision's first use (2026-12-15)
    std::thread([this] {
        for (;;) {
            std::function<void()> job;
            {
                std::unique_lock l(async_lock_);
                general_wake_.wait(l, [this] { return !general_jobs_.empty(); });
                job = std::move(general_jobs_.front());
                general_jobs_.pop_front();
            }
            job();
        }
    }).detach();
    LOGR("d3d12: %u threads compile new shaders and %u build pipelines in the background (%u cores)", n, np,
         std::thread::hardware_concurrency());
}

void D3D12Backend::AsyncGeneral(std::function<void()> job) {
    {
        std::lock_guard l(async_lock_);
        general_jobs_.push_back(std::move(job));
    }
    general_wake_.notify_one();
}

void D3D12Backend::AsyncPipeline(std::function<void()> job) {
    {
        std::lock_guard l(async_lock_);
        pipe_jobs_.push_back(std::move(job));
    }
    pipe_wake_.notify_one();
}

void D3D12Backend::Async(std::function<void()> job, bool ahead) {
    {
        std::lock_guard l(async_lock_);
        if (ahead) async_jobs_.push_front(std::move(job));
        else async_jobs_.push_back(std::move(job));
    }
    async_wake_.notify_one();
}

// the shader by hash if made: compiled in an earlier frame (or session), or just back from a worker; else null
ID3DBlob* D3D12Backend::TakeShader(uint64_t hash) {
    auto it = blobs_.find(hash);
    if (it != blobs_.end()) return it->second.Get();
    ComPtr<ID3DBlob> code;
    {
        std::lock_guard l(async_lock_);
        auto d = shader_done_.find(hash);
        if (d == shader_done_.end()) {
            skipped_frame_ = true;  // a worker still compiles it
            return nullptr;
        }
        code = d->second;
        shader_done_.erase(d);
        shader_pending_.erase(hash);
    }
    blobs_[hash] = code;  // null: failed, as Compile keeps it
    CacheShader(hash, code.Get());
    return code.Get();
}

// Compile's in the background: the shader if made, else null while a worker compiles it
ID3DBlob* D3D12Backend::CompileAsync(std::string src, const char* entry, const char* profile, uint64_t& hash,
                                     uint32_t flags, bool own_thread) {
    uint64_t profile_seed = Hash(profile, std::strlen(profile));
    uint64_t entry_seed = Hash(entry, std::strlen(entry), profile_seed);
    hash = Hash(src.data(), src.size(), flags == D3DCOMPILE_OPTIMIZATION_LEVEL1 ? entry_seed : entry_seed ^ flags);
    if (ID3DBlob* code = TakeShader(hash)) return code;
    if (blobs_.count(hash)) return nullptr;  // failed before
    {
        std::lock_guard l(async_lock_);
        if (!shader_pending_.insert(hash).second) return nullptr;
    }
    g_hitch.shaders++;
    // own_thread: the general shaders (~450 ms the first time on a PC) on a thread of their own, apart from the draws
    auto job = [this, src = std::move(src), entry, profile, hash, flags] {
        ComPtr<ID3DBlob> code, err;
        HRESULT hr = D3DCompile(src.data(), src.size(), nullptr, nullptr, nullptr, entry, profile,
                                flags, 0, &code, &err);
        if (FAILED(hr)) {
            LOGE("d3d12: %s compile failed: %s", profile, err ? static_cast<const char*>(err->GetBufferPointer()) : "?");
            LOGE("%s", src.c_str());
            code = nullptr;
        }
        std::lock_guard l(async_lock_);
        shader_done_[hash] = code;
    };
    if (own_thread) AsyncGeneral(std::move(job));
    else Async(std::move(job), true);
    skipped_frame_ = true;
    return nullptr;
}

// a full screen pass's pipeline: solid, no culling, one target, writing all channels; callers set the blend
D3D12_GRAPHICS_PIPELINE_STATE_DESC D3D12Backend::FullScreenPipelineDesc(ID3DBlob* vs, ID3DBlob* ps,
                                                                        DXGI_FORMAT rtv, uint32_t samples) const {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.pRootSignature = root_.Get();
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.DepthClipEnable = TRUE;
    d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    d.NumRenderTargets = 1;
    d.RTVFormats[0] = rtv;
    d.SampleDesc.Count = samples;
    return d;
}

ID3D12PipelineState* D3D12Backend::EnsureBlitPipeline(DXGI_FORMAT rtv, bool over, uint32_t samples) {
    auto& pso = blit_psos_[uint64_t(rtv) | uint64_t(over) << 32 | uint64_t(samples) << 40];
    if (pso) return pso.Get();
    uint64_t h;
    ID3DBlob* vs = Compile(kBlitHlsl, "vs", "vs_5_0", h);
    ID3DBlob* ps = Compile(kBlitHlsl, "psmain", "ps_5_0", h);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv, samples);
    if (over) {
        auto& blend = d.BlendState.RenderTarget[0];
        // premultiplied colour, the target keeps its alpha
        blend.BlendEnable = TRUE;
        blend.SrcBlend = D3D12_BLEND_ONE;
        blend.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
        blend.SrcBlendAlpha = D3D12_BLEND_ZERO;
        blend.DestBlendAlpha = D3D12_BLEND_ONE;
        blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso));
    return pso.Get();
}

// Pass's pipeline for the shader, kept in blit_psos_; null when it can't be made
ID3D12PipelineState* D3D12Backend::EnsurePassPipeline(const char* hlsl, const char* vs_entry, const char* entry,
                                                      DXGI_FORMAT rtv, float blend) {
    uint64_t seed = uint64_t(rtv) << 1 | (blend >= 0 ? 1 : 0);
    uint64_t source_seed = Hash(hlsl, std::strlen(hlsl), seed);
    uint64_t vs_seed = Hash(vs_entry, std::strlen(vs_entry), source_seed);
    auto& pso = blit_psos_[Hash(entry, std::strlen(entry), vs_seed)];
    if (pso) return pso.Get();
    uint64_t h;
    ID3DBlob* vs = Compile(hlsl, vs_entry, "vs_5_0", h);
    ID3DBlob* ps = Compile(hlsl, entry, "ps_5_0", h);
    if (!vs || !ps) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv);
    if (blend >= 0) {
        auto& b = d.BlendState.RenderTarget[0];
        b.BlendEnable = TRUE;
        b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_BLEND_FACTOR;
        b.DestBlend = b.DestBlendAlpha = D3D12_BLEND_INV_BLEND_FACTOR;
        b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    }
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso.Get();
}

void D3D12Backend::Pass(const char* hlsl, const char* entry, DXGI_FORMAT rtv, D3D12_CPU_DESCRIPTOR_HANDLE rh,
                        uint32_t w, uint32_t h, ID3D12Resource* const src[3], const DXGI_FORMAT fmt[3],
                        const float p[8], float blend) {
    PassWith(hlsl, "vs", entry, rtv, rh, w, h, src, fmt, p, blend);
}

void D3D12Backend::PassWith(const char* hlsl, const char* vs, const char* entry, DXGI_FORMAT rtv,
                            D3D12_CPU_DESCRIPTOR_HANDLE rh, uint32_t w, uint32_t h, ID3D12Resource* const src[3],
                            const DXGI_FORMAT fmt[3], const float p[8], float blend) {
    ID3D12PipelineState* pso = EnsurePassPipeline(hlsl, vs, entry, rtv, blend);
    if (!pso) return;
    uint32_t slot = AllocSrvSlots(4);
    for (int i = 0; i < 4; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = i < 3 && src[i] ? fmt[i] : kBgra;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(i < 3 ? src[i] : nullptr, &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, p, 8 * sizeof(float));
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    SetFullViewport(w, h);
    if (blend >= 0) {
        float f[4] = {blend, blend, blend, blend};
        cl_->OMSetBlendFactor(f);
        binds_ = {};
    }
    DrawFullScreen(pso, cb.gpu, slot);
    bound_rt_ = bound_ds_ = nullptr;
}

// a copy of the target to read while drawing to it
ID3D12Resource* D3D12Backend::Feedback(Target& t) {
    if (!t.fb) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = t.res->GetDesc();
        td.Flags = t.samples > 1 ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE;  // MSAA needs it
        t.fb_state = D3D12_RESOURCE_STATE_COPY_DEST;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, t.fb_state, nullptr,
                                                 IID_PPV_ARGS(&t.fb)))) {
            return nullptr;
        }
    }
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(t.fb.Get(), t.fb_state, D3D12_RESOURCE_STATE_COPY_DEST);
    cl_->CopyResource(t.fb.Get(), t.res.Get());
    Transition(t.fb.Get(), t.fb_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return t.fb.Get();
}

// the key's vertex attributes, ATTR0 to ATTR15 in register order; returns how many
uint32_t FillInputLayout(const PsoKey& k, D3D12_INPUT_ELEMENT_DESC el[16]) {
    uint32_t n = 0;
    for (uint32_t r = 0; r < 16; r++) {
        if (!((k.regs >> r) & 1)) continue;
        uint32_t e = k.elements[r];
        el[n++] = {"ATTR", r, DXGI_FORMAT(e & 0xFF), (e >> 8) & 0xFF, e >> 16,
                   D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
    }
    return n;
}

D3D12_PRIMITIVE_TOPOLOGY_TYPE TopologyType(uint32_t topo) {
    switch (topo) {
        case 0: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_POINT;
        case 1: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_LINE;
        default: return D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    }
}

constexpr uint32_t kFillWireframe = 0x1B01;  // D3DFILL_WIREFRAME
constexpr uint32_t kCullCw = 0x900;          // D3DCULL_CW

// a D3DCMP test on reversed depth: less and greater trade places
D3D12_COMPARISON_FUNC ReversedCmp(uint32_t v) {
    static const uint8_t mirror[8] = {0, 4, 2, 6, 1, 5, 3, 7};
    return D3D12_COMPARISON_FUNC(mirror[Cmp(v) - 1] + 1);
}

void FillDepthStencilDesc(const PsoKey& k, D3D12_DEPTH_STENCIL_DESC& ds) {
    ds.DepthEnable = k.zen;
    ds.DepthWriteMask = k.zwrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    ds.DepthFunc = ReversedCmp(k.zfunc);
    ds.StencilEnable = k.sten;
    ds.StencilReadMask = UINT8(k.smask);
    ds.StencilWriteMask = UINT8(k.swmask);
    D3D12_DEPTH_STENCILOP_DESC so{StencilOp(k.sfail), StencilOp(k.szfail), StencilOp(k.spass), Cmp(k.sfunc)};
    ds.FrontFace = ds.BackFace = so;
}

// everything of the pipeline but its input layout
void D3D12Backend::FillPipelineDesc(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps,
                                    D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) const {
    d.pRootSignature = root_.Get();
    d.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    d.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    auto& b = d.BlendState.RenderTarget[0];
    b.BlendEnable = k.blend;
    b.SrcBlend = Blend(k.src, false);
    b.DestBlend = Blend(k.dst, false);
    b.BlendOp = BlendOp(k.op);
    b.SrcBlendAlpha = Blend(k.src, true);
    b.DestBlendAlpha = Blend(k.dst, true);
    b.BlendOpAlpha = BlendOp(k.op);
    b.RenderTargetWriteMask = UINT8(k.wmask);
    d.SampleMask = UINT_MAX;
    d.RasterizerState.FillMode = k.fill == kFillWireframe ? D3D12_FILL_MODE_WIREFRAME : D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = k.cull ? D3D12_CULL_MODE_BACK : D3D12_CULL_MODE_NONE;
    d.RasterizerState.FrontCounterClockwise = k.ccw;
    d.RasterizerState.DepthBias = k.zbias;
    d.RasterizerState.SlopeScaledDepthBias = k.zslope;
    d.RasterizerState.DepthClipEnable = TRUE;
    FillDepthStencilDesc(k, d.DepthStencilState);
    d.PrimitiveTopologyType = TopologyType(k.topo);
    d.NumRenderTargets = k.has_rt ? 1 : 0;
    d.RTVFormats[0] = k.has_rt ? DXGI_FORMAT(k.rtfmt) : DXGI_FORMAT_UNKNOWN;
    d.DSVFormat = k.has_ds ? kDepthFormat : DXGI_FORMAT_UNKNOWN;
    d.SampleDesc.Count = std::max(k.samples, 1u);
}

// A point sprite is a square of the program's point size in console pixels (oPts, which SpriteSizeHlsl passes in
// tc3.x) with the sprite's coordinates across it, 0 to 1 from the top left, as the console makes them for stage 3.
std::string SpriteHlsl() {
    std::string s = PointHlsl();
    s.erase(s.find("[maxvertexcount"));
    return s + R"([maxvertexcount(4)]
void main(point VOut v[1], inout TriangleStream<VOut> strip) {
    float2 half_size = v[0].tc3.x * v[0].pos.w / surf.xy;  // in clip units, the target spans 2 across surf.xy pixels
    for (int i = 0; i < 4; i++) {
        VOut o = v[0];
        float2 corner = float2(i & 1, i >> 1);
        o.pos.x += (corner.x * 2 - 1) * half_size.x;
        o.pos.y -= (corner.y * 2 - 1) * half_size.y;
        o.tc0 = float4(corner, 0, 1);  // stage 3 drawn as stage 0 (SpriteStageZero)
        o.tc3 = o.tc0;
        strip.Append(o);
    }
}
)";
}

// a point is drawn as its whole console pixel, or a sprite as its square, by a geometry shader, solid, front facing
// and never culled
void D3D12Backend::ExpandPoints(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d, bool sprite) {
    uint64_t hash;
    ID3DBlob* gs = Compile(sprite ? SpriteHlsl() : PointHlsl(), "main", "gs_5_0", hash);
    if (!gs) return;
    d.GS = {gs->GetBufferPointer(), gs->GetBufferSize()};
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    d.RasterizerState.FrontCounterClockwise = FALSE;
}

// a line drawn as a filled strip one console pixel wide (LineHlsl), never culled
void D3D12Backend::ExpandLines(D3D12_GRAPHICS_PIPELINE_STATE_DESC& d) {
    uint64_t hash;
    ID3DBlob* gs = Compile(LineHlsl(), "main", "gs_5_0", hash);
    if (!gs) return;
    d.GS = {gs->GetBufferPointer(), gs->GetBufferSize()};
    d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
}

float D3D12Backend::TargetScale() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gw) return 1;
    return float(t->w) / float(t->gw);
}

// the XDK's screen space offset puts the console's positions half a pixel right and down of the host's, unless a
// program writes them without c-37; render target reads move back that far (TexUv)
float D3D12Backend::RenderTargetShift(const State& s, const DrawShaders& sh) const {
    bool offset = !sh.prog || ReadsViewportOffset(s.vs->program);
    return offset ? -0.5f * TargetScale() : 0.0f;
}

ID3D12PipelineState* D3D12Backend::EnsurePipeline(const PsoKey& k, ID3DBlob* vs, ID3DBlob* ps) {
    uint64_t h = Hash(&k, sizeof(k));
    auto it = psos_.find(h);
    if (it != psos_.end()) return it->second.Get();
    wchar_t name[24];  // its name in the pipeline library
    std::swprintf(name, 24, L"p%016llx", static_cast<unsigned long long>(h));
    {  // built by a worker (below, or the warm up): taken, and put in the library
        ComPtr<ID3D12PipelineState> built;
        bool back = false;
        {
            std::lock_guard l(async_lock_);
            auto d = pso_done_.find(h);
            if (d != pso_done_.end()) {
                built = d->second;
                pso_done_.erase(d);
                pso_pending_.erase(h);
                back = true;
            } else if (pso_pending_.count(h)) {
                skipped_frame_ = true;
                return nullptr;  // still building: the draw waits, the frame held
            }
        }
        if (back) {
            if (built && pso_lib_) {
                std::lock_guard l(lib_lock_);
                // one the warm up loaded from the library is in it already (refused)
                if (SUCCEEDED(pso_lib_->StorePipeline(name, built.Get())))
                    pso_lib_dirty_ = true, pso_lib_stored_ = std::chrono::steady_clock::now();
            }
            if (built) RememberPipeline(k, h);
            psos_[h] = built;
            return built.Get();
        }
    }
    D3D12_INPUT_ELEMENT_DESC el[16];
    uint32_t n = FillInputLayout(k, el);
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
    d.InputLayout = {el, n};
    FillPipelineDesc(k, vs, ps, d);
    if (k.topo == uint32_t(Topology::Points)) ExpandPoints(d, k.sprite);
    if (k.topo == uint32_t(Topology::Lines)) ExpandLines(d);
    ComPtr<ID3D12PipelineState> pso;
    g_perf.psos++;
    g_hitch.psos++;
    HitchScope hitch_pso{g_hitch.pso};
    // from the pipeline library (a pipeline built in an earlier session, at once), or built by a worker: the desc and
    // its input layout copied for it (the shaders' bytecode stays in blobs_), the draw left out until it is back
    if (pso_lib_) {
        std::lock_guard l(lib_lock_);
        if (SUCCEEDED(pso_lib_->LoadGraphicsPipeline(name, &d, IID_PPV_ARGS(&pso)))) {
            RememberPipeline(k, h);
            psos_[h] = pso;
            return pso.Get();
        }
    }
    {
        std::lock_guard l(async_lock_);
        pso_pending_.insert(h);
    }
    std::vector<D3D12_INPUT_ELEMENT_DESC> layout(el, el + n);
    AsyncPipeline([this, d, layout = std::move(layout), h]() mutable {
        d.InputLayout = {layout.data(), uint32_t(layout.size())};
        ComPtr<ID3D12PipelineState> built;
        bool failed = FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&built)));
        if (failed) {
            LOGE("d3d12: pipeline creation failed");
            built = nullptr;
        }
        std::lock_guard l(async_lock_);
        pso_done_[h] = built;
    });
    skipped_frame_ = true;
    return nullptr;
}

// a pipeline drawn for the first time: its key kept for the next start's warm up
void D3D12Backend::RememberPipeline(const PsoKey& k, uint64_t h) {
    if (!pso_keys_ || !pso_keys_known_.insert(h).second) return;
    std::fwrite(&k, sizeof(k), 1, pso_keys_);
    std::fflush(pso_keys_);
}

// The pipelines drawn in earlier runs, built by the workers behind any the frame waits for: from the library (fast),
// or made again when it was not taken (a new driver). Their first draw then finds them made. Points are left out (their
// geometry shader is compiled on the render thread)
void D3D12Backend::WarmPipelines(std::vector<PsoKey> keys) {
    struct Count {
        std::atomic<uint32_t> left{0}, built{0}, loaded{0};
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    };
    auto count = std::make_shared<Count>();
    uint32_t queued = 0;
    for (const PsoKey& k : keys) {
        // points and lines take a geometry shader (ExpandPoints, ExpandLines), made on the render thread: built without it
        // here a warmed line pipeline drew the plain lines (Black Arrow's crosshair ring, an F3 at host size, 2026-12-14)
        if (k.topo == uint32_t(Topology::Points) || k.topo == uint32_t(Topology::Lines)) continue;
        auto v = blobs_.find(k.vs), p = blobs_.find(k.ps);
        if (v == blobs_.end() || p == blobs_.end() || !v->second || !p->second) continue;
        queued++;
    }
    count->left = queued;
    for (const PsoKey& k : keys) {
        // points and lines take a geometry shader (ExpandPoints, ExpandLines), made on the render thread: built without it
        // here a warmed line pipeline drew the plain lines (Black Arrow's crosshair ring, an F3 at host size, 2026-12-14)
        if (k.topo == uint32_t(Topology::Points) || k.topo == uint32_t(Topology::Lines)) continue;
        auto v = blobs_.find(k.vs), p = blobs_.find(k.ps);
        if (v == blobs_.end() || p == blobs_.end() || !v->second || !p->second) continue;
        Async([this, k, vs = v->second, ps = p->second, count] {
            uint64_t h = Hash(&k, sizeof(k));
            D3D12_INPUT_ELEMENT_DESC el[16];
            uint32_t n = FillInputLayout(k, el);
            D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
            d.InputLayout = {el, n};
            FillPipelineDesc(k, vs.Get(), ps.Get(), d);
            wchar_t name[24];
            std::swprintf(name, 24, L"p%016llx", static_cast<unsigned long long>(h));
            ComPtr<ID3D12PipelineState> pso;
            bool loaded = false;
            if (pso_lib_) {
                std::lock_guard l(lib_lock_);
                loaded = SUCCEEDED(pso_lib_->LoadGraphicsPipeline(name, &d, IID_PPV_ARGS(&pso)));
            }
            if (!loaded && FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) pso = nullptr;
            if (pso) {
                (loaded ? count->loaded : count->built)++;
                std::lock_guard l(async_lock_);
                pso_done_.emplace(h, pso);  // one the render thread made meanwhile is kept
            }
            if (--count->left == 0)
                LOGR("d3d12: warm up done: %u pipelines from the library, %u built, in %.1f s", count->loaded.load(),
                     count->built.load(),
                     std::chrono::duration<double>(std::chrono::steady_clock::now() - count->start).count());
        });
    }
    LOGR("d3d12: warm up: %u pipelines from earlier runs being made (%zu kept)", queued, keys.size());
}

TexKind TextureKind(const TextureDesc& d) {
    if (d.cube) return kTexCube;
    if (d.depth > 1) return kTex3D;
    return kTex2D;
}

constexpr float kUpscaledMin = 1.01f;  // host texels per console texel past rounding: the target is upscaled

bool FeedsDependentStage(const State& s, int i);

ID3D12Resource* D3D12Backend::BindTargetTexture(const State& s, int stage, const TextureDesc& d, Target& t, bool box,
                                                DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    D3D12_SHADER_RESOURCE_VIEW_DESC& sv = stages.sv[stage];
    if (&t == draw_ds_) return nullptr;
    bool feedback = &t == draw_rt_;
    stages.rt[stage] = true;
    info.flags |= kTexTarget;
    if (!t.depth && LatchCpuWrite(t)) {
        Surface su;
        su.header = s.textures[size_t(stage)];
        UploadTarget(t, su);
    }
    info.kind = kTex2D;
    // a pass shrinking it averages each tap over a console texel, else upscaled taps skip texels and ghost
    Target* rt = FindTarget(s.rt, false);
    float k = float(t.w) / (t.gw * stages.k[stage]);
    if (!t.depth && box && k > kUpscaledMin && rt && rt != &t && (t.gw > rt->gw || t.gh > rt->gh)) {
        stages.wide[stage] = k;
        info.flags |= kTexWide;
    }
    if (ext_) ext_->Sampled(d, &t, 0, info);
    sv.Format = t.depth ? kDepthRead : t.fmt;
    // the console reads the pixels it is about to overwrite: give the draw a copy
    // (a multisampled target is read from its one sample copy, which is apart from it while it is drawn to)
    // F3: what a draw reading its own target reads (Rainbow Six 3's steam haze reads a normal map drawn just
    // before), saved before the read is bound: the save leaves the target in the copy state
    if (cap_ && feedback) {
        char name[40];
        snprintf(name, sizeof(name), "%04u_reads_%08X_%ux", cap_i_, t.data, t.samples);
        CapSave(t, name);
    }
    if (feedback && t.samples <= 1) return Feedback(t);
    // its own multisampled target whose colour a later stage takes as a direction: a copy of every sample, the shader
    // reading the first (kTexFirstSample: the samples' average at an edge is no direction)
    if (feedback && !t.depth && s.ps && FeedsDependentStage(s, stage)) {
        ID3D12Resource* r = Feedback(t);
        if (!r) return nullptr;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DMS;
        info.flags |= kTexFirstSample;
        info.kind = kTex2D;
        return r;
    }
    ID3D12Resource* r = Single(t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (t.depth) info.shadow = ShadowDepthKind(d.format);
    info.kind = kTex2D;
    return r;
}

bool SameTexture(const Tex& tx, const TextureDesc& d) {
    return tx.res && tx.d.format == d.format && tx.d.width == d.width && tx.d.height == d.height &&
           tx.d.depth == d.depth && tx.d.levels == d.levels && tx.d.cube == d.cube && tx.d.pitch == d.pitch;
}

// false when the texture could not be made, its entry dropped
bool D3D12Backend::CreateTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, uint64_t key) {
    g_perf.newtex++;
    g_hitch.texs++;
    HitchScope hitch_tex{g_hitch.tex};
    if (tx.res) CurrentFrame().garbage.push_back(tx.res);
    tx = Tex{};
    tx.d = d;
    tx.fmt = HostFormat(fi.host);
    bool bc = fi.compressed;
    uint32_t w = d.width;
    uint32_t h = d.height;
    tx.levels = d.levels;
    if (bc && ((w & 3) || (h & 3))) {
        w = (w + 3) & ~3u;
        h = (h + 3) & ~3u;
        tx.levels = 1;
    }
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td{};
    td.Dimension = d.depth > 1 ? D3D12_RESOURCE_DIMENSION_TEXTURE3D : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = w;
    td.Height = h;
    td.DepthOrArraySize = UINT16(d.cube ? 6 : d.depth);
    td.MipLevels = UINT16(tx.levels);
    td.Format = tx.fmt;
    td.SampleDesc.Count = 1;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&tx.res)))) {
        textures_.erase(key);
        return false;
    }
    return true;
}

void CopyLevelRows(uint8_t* out, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT& fp, UINT rows, UINT64 row_size,
                   const std::vector<uint8_t>& px, uint32_t pitch) {
    uint32_t slices = fp.Footprint.Depth;
    size_t src_rows = pitch ? px.size() / pitch / std::max(slices, 1u) : 0;
    for (uint32_t z = 0; z < slices; z++) {
        for (uint32_t y = 0; y < rows; y++) {
            uint8_t* dst = out + (size_t(z) * rows + y) * fp.Footprint.RowPitch;
            if (y < src_rows) {
                std::memcpy(dst, &px[(size_t(z) * src_rows + y) * pitch], std::min<size_t>(pitch, row_size));
            } else {
                std::memset(dst, 0, size_t(row_size));
            }
        }
    }
}

void D3D12Backend::UploadTextureLevel(Tex& tx, uint32_t f, uint32_t l, const std::vector<uint8_t>& px,
                                      uint32_t pitch) {
    D3D12_RESOURCE_DESC rd = tx.res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    uint32_t sub = f * tx.levels + l;
    dev_->GetCopyableFootprints(&rd, sub, 1, 0, &fp, &rows, &row_size, &bytes);
    Alloc a = Upload(bytes, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    CopyLevelRows(a.cpu, fp, rows, row_size, px, pitch);
    fp.Offset = a.off;
    D3D12_TEXTURE_COPY_LOCATION dl{tx.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    dl.SubresourceIndex = sub;
    D3D12_TEXTURE_COPY_LOCATION sl{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    sl.PlacedFootprint = fp;
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
}

void D3D12Backend::UploadTexture(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint8_t* p,
                                 const uint32_t* colours, bool same) {
    D3D12_RESOURCE_STATES st = same ? D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(tx.res.Get(), st, D3D12_RESOURCE_STATE_COPY_DEST);
    uint32_t faces = d.cube ? 6 : 1;
    std::vector<uint8_t> px;
    for (uint32_t f = 0; f < faces; f++) {
        for (uint32_t l = 0; l < tx.levels; l++) {
            uint32_t pitch;
            DecodeLevel(d, l, f, p, colours, px, pitch);
            if (ext_) ext_->Decoded(d, fi, f, l, px, pitch, tx.flags);
            UploadTextureLevel(tx, f, l, px, pitch);
        }
    }
    Transition(tx.res.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

void FillTextureView(const Tex& tx, const TextureDesc& d, D3D12_SHADER_RESOURCE_VIEW_DESC& sv) {
    sv.Format = tx.fmt;
    if (d.cube) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
        sv.TextureCube.MipLevels = tx.levels;
    } else if (d.depth > 1) {
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
        sv.Texture3D.MipLevels = tx.levels;
    } else {
        sv.Texture2D.MipLevels = tx.levels;
    }
}

// a P8 texture's palette: its colours, their address (part of the texture's key) and their hash, all 0 without one
struct StagePalette {
    uint32_t colours[256] = {};
    uint32_t va = 0;
    uint64_t hash = 0;
};

// a P8 texture is decoded with the stage's palette: 256 colours, fewer by the size code in the top two bits
void ReadStagePalette(const State& s, int stage, const TextureDesc& d, StagePalette& palette) {
    constexpr uint32_t kFmtP8 = 0x0B;          // D3DFMT_P8
    constexpr uint32_t kPaletteCommon = 0;     // D3DPalette: Common, its top two bits the size code
    constexpr uint32_t kPaletteData = 4;       // D3DPalette: Data, physical address of the colours
    constexpr uint32_t kPaletteSizeShift = 30;
    if (d.format != kFmtP8 || !s.palettes[size_t(stage)]) return;
    uint32_t header = s.palettes[size_t(stage)];
    palette.va = mem::VirtualFromPhysical(kernel::R32(header + kPaletteData));
    uint32_t size_code = kernel::R32(header + kPaletteCommon) >> kPaletteSizeShift;
    size_t bytes = (std::size(palette.colours) >> size_code) * sizeof(uint32_t);
    std::memcpy(palette.colours, kernel::HostPtr(palette.va), bytes);
    palette.hash = Hash(palette.colours, sizeof(palette.colours));
}

// a texture in guest memory: made again when its layout changed, uploaded again when its bytes did
ID3D12Resource* D3D12Backend::BindGuestTexture(const State& s, int stage, const TextureDesc& d, const FormatInfo& fi,
                                               DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    StagePalette palette;
    ReadStagePalette(s, stage, d, palette);
    const uint64_t key = uint64_t(palette.va) << 32 | d.data;
    const uint32_t* colours = palette.va ? palette.colours : nullptr;
    Tex& tx = textures_[key];
    uint32_t total = TotalSize(d);
    bool same = SameTexture(tx, d);
    if (!same && !CreateTexture(tx, d, fi, key)) return nullptr;
    // cheap change check once per frame: lock epochs plus a sample of the bytes
    if (tx.frame != presents_ + 1 || !same || tx.palette != palette.hash) {
        tx.frame = presents_ + 1;
        tx.palette = palette.hash;
        const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
        auto perf_t = PerfClock::now();
        uint64_t sig = MemSig(d.data, total) ^ DirtyEpoch(d.data) ^ palette.hash;
        g_perf.sig += PerfMs(perf_t);
        if (sig != tx.sig || !same) {
            PerfScope perf_up{g_perf.texup};
            g_perf.texups++;
            g_perf.texup_bytes += total;
            tx.sig = sig;
            UploadTexture(tx, d, fi, p, colours, same);
            tx.pack_gen = 0;
        }
    }
    if (tx.pack_gen != texturedumper::Generation()) LatchPackKey(tx, d, fi, colours);
    texturedumper::Drawn(tx.key);  // the game side's watched textures
    if (stage == 0) stage0_key_ = tx.key;  // for texturedumper::DrawnBoxes
    if (tx.pack_key) LatchPackImage(tx);
    // the replacement, unless the game keeps its own for this draw (GameInfo::texture_swap: split screen's icons)
    bool swap = tx.swap && (!app::kGame.texture_swap || app::kGame.texture_swap(tx.key, draw_box_, draw_boxed_));
    const Tex& drawn = swap ? *tx.swap : tx;
    FillTextureView(drawn, d, stages.sv[stage]);
    if (fi.depth) info.shadow = ShadowDepthKind(d.format);
    if (ext_) ext_->Sampled(d, nullptr, tx.flags, info);
    return drawn.res.Get();
}

// after new bytes or a texture setting change: the name the pack and the dumps know the bytes by
void D3D12Backend::LatchPackKey(Tex& tx, const TextureDesc& d, const FormatInfo& fi, const uint32_t* colours) {
    const uint8_t* p = static_cast<const uint8_t*>(kernel::HostPtr(d.data));
    tx.pack_gen = texturedumper::Generation();
    tx.swap = nullptr;
    uint64_t key = texturedumper::Key(d, fi, p, colours);
    tx.key = key;
    texturedumper::Dump(key, d, p, colours);
    texturedumper::Make(key, d, p, colours);  // a game's own image from these bytes, the first time
    // dumping alone keys the bytes too: the pack image is not drawn then
    tx.pack_key = texturedumper::Replacing() ? key : 0;
}

// the pack image for tx's bytes once it has loaded; textures with the same bytes share its GPU copy
void D3D12Backend::LatchPackImage(Tex& tx) {
    auto it = pack_textures_.find(tx.pack_key);
    if (it == pack_textures_.end()) {
        texturedumper::Image img;
        texturedumper::Lookup got = texturedumper::Take(tx.pack_key, img);
        if (got == texturedumper::Lookup::Loading) return;
        if (got == texturedumper::Lookup::None) {
            tx.pack_key = 0;
            return;
        }
        it = pack_textures_.emplace(tx.pack_key, Tex{}).first;
        CreatePackTexture(it->second, img);
    }
    if (it->second.res) tx.swap = &it->second;
    tx.pack_key = 0;
}

void D3D12Backend::CreatePackTexture(Tex& r, const texturedumper::Image& img) {
    r.fmt = img.format;
    r.levels = uint32_t(img.levels.size());
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(r.fmt, img.width, img.height);
    td.MipLevels = UINT16(r.levels);
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&r.res)))) {
        LOGE("texture pack: a %ux%u image could not be made", img.width, img.height);
        return;
    }
    for (uint32_t l = 0; l < r.levels; l++) UploadTextureLevel(r, 0, l, img.levels[l].px, img.levels[l].pitch);
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    Transition(r.res.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

// the pack's files changed: each image is made again when next drawn; Generation moved on, so every texture lets
// go of its old copy before it draws
void D3D12Backend::ReleasePackTextures() {
    for (auto& entry : pack_textures_) CurrentFrame().garbage.push_back(entry.second.res);
    pack_textures_.clear();
}

ID3D12Resource* D3D12Backend::BindTexture(const State& s, int stage, DrawTextures& stages) {
    TexInfo& info = stages.info[stage];
    D3D12_SHADER_RESOURCE_VIEW_DESC& sv = stages.sv[stage];
    info = {};
    sv = {};
    stages.rt[stage] = false;
    stages.k[stage] = 1;
    stages.wide[stage] = 0;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sv.Texture2D.MipLevels = 1;
    TextureDesc d;
    if (!s.textures[size_t(stage)] || !Describe(s.textures[size_t(stage)], d)) return nullptr;
    const FormatInfo& fi = Format(d.format);
    info.kind = TextureKind(d);
    info.rect = d.linear;

    // rendered by the GPU: sample the target itself; DXT data loaded over a target's memory is not it
    uint64_t alt = 0;
    bool box = true;
    if (ext_) ext_->Sample(d.data, fi.depth, stage, alt, stages.k[stage], box);
    auto tit = targets_.find(SizedTargetKey(d.data, fi.depth, d.width, d.height) | alt);
    if (tit != targets_.end() && !d.cube && d.depth == 1 && !fi.compressed) {
        // memory the CPU has written since the GPU last drew into it is the CPU's picture, read as a texture: Ghost
        // Recon 2's briefing movies decode every other frame into the memory of the target its missions draw water
        // and glow into (0x03459000, 640x480); read through the target, those frames came out shifted against the
        // others and the movie shook, from the first mission played until the game was closed (F8; user, 2026-11-27)
        Target& t = tit->second;
        if (!t.depth && LatchCpuWrite(t)) {
            static int told = 0;
            if (!t.cpu && told++ < 12) LOGR("d3d12: target %08X %ux%u written by the CPU: read as a texture", t.data, t.gw, t.gh);
            t.cpu = true;
        }
        if (!t.cpu) return BindTargetTexture(s, stage, d, t, box, stages);
    } else if (!fi.depth && !fi.compressed && fi.bits == 32 && !d.cube && d.depth == 1) {
        // the depth buffer's memory read as a colour texture: Rainbow Six 3's glow keeps a pixel's colour by the
        // stencil byte of its depth buffer (0x03C6C000 as LIN_B8G8R8A8); read from guest memory it was stale and
        // passed only a band across the middle, blurred and added as a streak over the screen (user, 2026-12-07)
        auto dit = targets_.find(SizedTargetKey(d.data, true, d.width, d.height));
        if (dit != targets_.end() && dit->second.depth && &dit->second != draw_ds_) {
            if (ID3D12Resource* r = DepthAsColour(dit->second, d.format)) {
                stages.rt[stage] = true;
                info.flags |= kTexTarget;
                info.kind = kTex2D;
                sv.Format = kBgra;
                return r;
            }
        }
    }
    return BindGuestTexture(s, stage, d, fi, stages);
}

const char* kDepthColourHlsl = R"(
cbuffer P : register(b1) { float4 sel; float4 opt; };
Texture2D<float> dep : register(t0);
Texture2D<uint2> sten : register(t1);
Texture2DMS<float> dep_ms : register(t2);
Texture2DMS<uint2> sten_ms : register(t3);
struct O { float4 p : SV_Position; };
O vs(uint id : SV_VertexID) {
    O o;
    float2 t = float2((id << 1) & 2, id & 2);
    o.p = float4(t * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}
// opt: x reversed z, y a w buffer's scale (0 a z buffer), z its far w; sel: the byte each channel shows
float4 bytes(float s, uint st) {
    float z = opt.y > 0 ? (opt.z - s / opt.y) / opt.z : (opt.x > 0 ? 1 - s : s);
    uint d = (uint)round(saturate(z) * 16777215.0);
    float b[4] = {float(st & 255), float(d & 255), float((d >> 8) & 255), float(d >> 16)};
    return float4(b[(int)sel.x], b[(int)sel.y], b[(int)sel.z], b[(int)sel.w]) / 255.0;
}
float4 one(O i) : SV_Target {
    int3 px = int3(i.p.xy, 0);
    return bytes(dep.Load(px), sten.Load(px).g);
}
float4 multi(O i) : SV_Target {
    int2 px = int2(i.p.xy);
    return bytes(dep_ms.Load(px, 0), sten_ms.Load(px, 0).g);
}
)";

ID3D12Resource* D3D12Backend::DepthAsColour(Target& t, uint32_t fmt) {
    // the channel each memory byte lands in, as texture.cpp reads the format (bytes: stencil, depth low, mid, top)
    float sel[4];
    switch (fmt) {
        case 0x06: case 0x12: sel[0] = 2, sel[1] = 1, sel[2] = 0, sel[3] = 3; break;  // memory B G R A
        case 0x3A: case 0x3F: sel[0] = 0, sel[1] = 1, sel[2] = 2, sel[3] = 3; break;  // R G B A
        case 0x3B: case 0x40: sel[0] = 1, sel[1] = 2, sel[2] = 3, sel[3] = 0; break;  // A R G B
        case 0x3C: case 0x41: sel[0] = 3, sel[1] = 2, sel[2] = 1, sel[3] = 0; break;  // A B G R
        default: return nullptr;
    }
    DepthColour& dc = depth_colour_[t.data];
    if (dc.res && dc.src == t.res.Get() && dc.fmt == fmt && dc.writes == t.writes) {
        Transition(dc.res.Get(), dc.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        return dc.res.Get();
    }
    if (!dc.res || dc.src != t.res.Get()) {
        if (dc.res) CurrentFrame().garbage.push_back(dc.res);
        dc.res.Reset();
        if (dc.rtv == UINT32_MAX) {
            if (free_rtv_.empty()) return nullptr;
            dc.rtv = free_rtv_.back();
            free_rtv_.pop_back();
        }
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(kBgra, t.w, t.h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        dc.state = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, dc.state, nullptr,
                                                 IID_PPV_ARGS(&dc.res)))) {
            return nullptr;
        }
        dev_->CreateRenderTargetView(dc.res.Get(), nullptr, Cpu(rtv_heap_.Get(), dc.rtv, rtv_inc_));
        dc.src = t.res.Get();
        LOGR("d3d12: depth %08X %ux%u read as colour format %X", t.data, t.gw, t.gh, fmt);
    }
    bool ms = t.samples > 1;
    ID3D12PipelineState* pso = EnsurePassPipeline(kDepthColourHlsl, "vs", ms ? "multi" : "one", kBgra, -1);
    if (!pso) return nullptr;
    Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(dc.res.Get(), dc.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    uint32_t slot = AllocSrvSlots(4);
    for (int i = 0; i < 4; i++) {
        bool used = (i >= 2) == ms;
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = i & 1 ? DXGI_FORMAT_X32_TYPELESS_G8X24_UINT : kDepthRead;
        sv.ViewDimension = i >= 2 ? D3D12_SRV_DIMENSION_TEXTURE2DMS : D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        if (i < 2) {
            sv.Texture2D.MipLevels = 1;
            sv.Texture2D.PlaneSlice = i & 1;
        }
        dev_->CreateShaderResourceView(used ? t.res.Get() : nullptr, &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    float p[8] = {sel[0], sel[1], sel[2], sel[3], g_reversed_depth ? 1.0f : 0.0f,
                  scene_w_buffer_ ? scene_w_scale_ : 0.0f, scene_far_w_, 0};
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, p, sizeof(p));
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), dc.rtv, rtv_inc_);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    SetFullViewport(t.w, t.h);
    DrawFullScreen(pso, cb.gpu, slot);
    bound_rt_ = bound_ds_ = nullptr;
    dc.fmt = fmt;
    dc.writes = t.writes;
    Transition(dc.res.Get(), dc.state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return dc.res.Get();
}

// D3DTEXF: 1 point, 2 linear, 3 anisotropic
constexpr uint32_t kTexfLinear = 2;
constexpr uint32_t kTexfAnisotropic = 3;
// D3DTADDRESS values the samplers test
constexpr uint32_t kTaddressWrap = 1;
constexpr uint32_t kTaddressClamp = 3;

// whether a later stage of the pixel program takes stage i's colour as coordinates or a direction: bump env map
// (6, 7), brdf and the dot products (8 to 0xE, 0x11, 0x12), dependent ar and gb (0xF, 0x10); stage 1 reads stage 0, 2
// and 3 the stage their input texture field names (as shaders.cpp TexFetch)
bool FeedsDependentStage(const State& s, int i) {
    uint32_t modes = s.rs[kRsPsTextureModes], input = s.ps->def[56];
    for (int j = i + 1; j < 4; j++) {
        uint32_t m = (modes >> (j * 5)) & 0x1F;
        uint32_t from = j == 1 ? 0 : j == 2 ? (input >> 16) & 0xF : (input >> 20) & 0xF;
        if (m >= 6 && m <= 0x12 && from == uint32_t(i)) return true;
    }
    return false;
}

D3D12_SAMPLER_DESC StageSampler(const State& s, int i, const DrawTextures& stages, bool clamp, bool fixed,
                                uint32_t aniso) {
    D3D12_SAMPLER_DESC sd = {};
    const auto& t = s.tss[size_t(i)];
    uint32_t mag = t[kTssMagFilter];
    uint32_t min = t[kTssMinFilter];
    // a render target whose colours a later stage takes as a direction (bump env map, dot products) is read at
    // its texel: a full screen pass reads it on the texel corners (the console's half pixel), and a blend of a
    // normal and the scene beside it is a direction pointing anywhere. Rainbow Six 3's steam haze drew a dotted
    // line along its normal map's stepped edge (F3, 0081 at the pipe: normal 8080FF read, a dark pixel written;
    // user, 2026-12-14)
    if (stages.rt[i] && s.ps && FeedsDependentStage(s, i)) mag = min = 1;
    uint32_t mip = t[kTssMipFilter];
    auto lin = [](uint32_t f) { return f >= kTexfLinear; };
    D3D12_FILTER_TYPE fmin = lin(min) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmag = lin(mag) ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    D3D12_FILTER_TYPE fmip = mip == kTexfLinear ? D3D12_FILTER_TYPE_LINEAR : D3D12_FILTER_TYPE_POINT;
    sd.Filter = D3D12_FILTER(fmin << 4 | fmag << 2 | fmip);
    bool anisotropic = min == kTexfAnisotropic || mag == kTexfAnisotropic;
    uint32_t an = anisotropic ? std::max<uint32_t>(t[kTssMaxAnisotropy], 1) : 1;
    // forced only where the title filters across mip levels and the texture has them
    if (aniso && lin(min) && mip && stages.sv[i].Texture2D.MipLevels > 1 && !stages.info[i].shadow) an = aniso;
    if (an > 1) {
        sd.Filter = D3D12_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = std::min<uint32_t>(an, 16);
    }
    // clamp: the draw's coordinates all lie in 0..1 (UnitTexcoords), so wrap is read as clamp, unless the fixed
    // function moves this stage's out of that range with a texture matrix or generates them
    if (fixed && ((t[kTssTexCoordIndex] >> 16 & 7) || (t[kTssTextureTransformFlags] & 7))) clamp = false;
    sd.AddressU = Address(clamp && t[kTssAddressU] == kTaddressWrap ? kTaddressClamp : t[kTssAddressU]);
    sd.AddressV = Address(clamp && t[kTssAddressV] == kTaddressWrap ? kTaddressClamp : t[kTssAddressV]);
    sd.AddressW = Address(t[kTssAddressW]);
    // the title can ask past the range the hardware takes
    sd.MipLODBias = std::clamp(Bits(t[kTssMipLodBias]), D3D12_MIP_LOD_BIAS_MIN, D3D12_MIP_LOD_BIAS_MAX);
    sd.MinLOD = float(t[kTssMaxMipLevel]);
    sd.MaxLOD = mip ? D3D12_FLOAT32_MAX : sd.MinLOD;
    Color(t[kTssBorderColor], sd.BorderColor);
    if (stages.info[i].shadow) {
        // the console tests texel OP r, D3D12 tests r OP texel; with both reversed (g_reversed_depth) it is the same OP
        sd.Filter = lin(min) || lin(mag) ? D3D12_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT
                                         : D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
        sd.ComparisonFunc = Cmp(s.rs[kRsShadowFunc]);
        sd.MaxAnisotropy = 0;
        // the border is a depth too: stored reversed like the texels, or a far border reads as near and everything past
        // the shadow map's edge is in shadow (Ghost Recon 2: the ground darkened round a bright square under the
        // player, 2026-11-19)
        if (g_reversed_depth)
            for (float& c : sd.BorderColor) c = 1.0f - c;
        LOG_FIRST(4, "d3d12: shadow sampler stage %d address %u %u border %08X func %X", i, t[kTssAddressU], t[kTssAddressV],
                  t[kTssBorderColor], s.rs[kRsShadowFunc]);
    }
    return sd;
}

uint32_t D3D12Backend::EnsureStageSamplers(const State& s, const DrawTextures& stages, bool clamp, bool fixed) {
    D3D12_SAMPLER_DESC sd[4];
    uint32_t aniso = app::Get().aniso;
    for (int i = 0; i < 4; i++) sd[i] = StageSampler(s, i, stages, clamp, fixed, aniso);
    uint64_t key = Hash(sd, sizeof(sd));
    auto it = samplers_.find(key);
    if (it != samplers_.end()) return it->second;
    if (smp_used_ + 4 > kSamplerCount) {
        samplers_.clear();
        smp_used_ = 0;
    }
    uint32_t base = smp_used_;
    smp_used_ += 4;
    for (int i = 0; i < 4; i++) dev_->CreateSampler(&sd[i], Cpu(smp_heap_.Get(), base + i, smp_inc_));
    samplers_[key] = base;
    return base;
}

uint32_t SimpleState(const State& s, uint32_t method) {
    return s.simple[method >> 2];
}

constexpr uint32_t kQuadVertices = 6;  // a quad drawn as two triangles

DrawShaders ClassifyShaders(const State& s, const Assembled& a, uint32_t count) {
    DrawShaders sh;
    // a shader made from a declaration alone (no program) is the fixed function pipeline on those inputs
    sh.prog = IsShaderHandle(s.vs_handle) && s.vs && !s.vs->program.empty();
    // up to a quad with no depth test: it may be a pass over the whole target, see QuadHlsl; points never are
    bool points = a.topology == Topology::Points;
    sh.quad = count <= kQuadVertices && !s.rs[kRsZEnable] && !points;
    sh.fixed_transform = !sh.prog && !a.pretransformed;
    sh.sprite = points && sh.prog && s.rs[kRsPointSpriteEnable];
    if (!sh.prog) sh.fk = MakeFixedKey(s);
    return sh;
}

// the program's hash is cached in the guest shader object
void EnsureProgramHash(const State& s) {
    if (!s.vs->hash) s.vs->hash = Hash(s.vs->program.data(), s.vs->program.size() * 4) | 1;
}

// vertex shader cache key salts
constexpr uint64_t kDeclarationSalt = 0x10000;    // fixed function seed, above the 16 bit register mask
constexpr uint64_t kPretransformedSalt = 0x5A5A;  // screen space fixed function vertices, apart from untransformed
constexpr uint64_t kQuadSalt = 0xC3C30000;        // the QuadHlsl variant, apart from the plain shader
constexpr uint64_t kSpriteSalt = 0x3C3C0000;      // the SpriteSizeHlsl variant

uint64_t VertexKey(const State& s, const Assembled& a, const DrawShaders& sh) {
    uint64_t seed = sh.prog ? s.vs->hash ^ a.regs : Hash(&s.vs_handle, 4, a.regs | kDeclarationSalt);
    uint64_t vkey = Hash(&a.decode, 8, seed);
    if (!sh.prog && a.pretransformed) vkey ^= kPretransformedSalt;
    if (sh.quad) vkey ^= kQuadSalt;
    if (sh.sprite) vkey ^= kSpriteSalt;
    if (!sh.prog) vkey = Hash(&sh.fk, sizeof(sh.fk), vkey);
    return vkey;
}

// a point sprite's program hands its point size to SpriteHlsl in tc3, whose coordinates the sprite makes
std::string SpriteSizeHlsl(std::string s) {
    const char* tc3 = "    o.tc3 = oT3;\n";
    size_t at = s.find(tc3);
    if (at == std::string::npos) {
        LOGE("d3d12: a vertex shader no longer fits SpriteSizeHlsl");
        return s;
    }
    s.replace(at, std::strlen(tc3), "    o.tc3 = oPts;\n");
    return s;
}

std::string VertexHlsl(const State& s, const Assembled& a, const DrawShaders& sh) {
    if (sh.prog) {
        std::string src = VertexProgramHlsl(s.vs->program, a.regs, a.decode);
        return sh.sprite ? SpriteSizeHlsl(std::move(src)) : src;
    }
    return FixedVertexHlsl(a.regs, a.pretransformed, a.decode, sh.fk);
}

// sets sh.vh and sh.vs_code, compiling the shader on a cache miss
void D3D12Backend::EnsureVertexShader(const State& s, const Assembled& a, DrawShaders& sh) {
    auto vit = shader_src_.find(sh.vkey);
    if (vit != shader_src_.end()) {
        sh.vh = vit->second;
        sh.vs_code = TakeShader(sh.vh);  // null while a worker still compiles it
        return;
    }
    std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
    sh.vs_code = CompileAsync(sh.quad ? QuadHlsl(std::move(src)) : std::move(src), "main", "vs_5_0", sh.vh);
    shader_src_[sh.vkey] = sh.vh;
}

bool D3D12Backend::BindStageTexturesAndTargets(const State& s, DrawTextures& stages) {
    draw_rt_ = bound_rt_;
    draw_ds_ = bound_ds_;
    {
        PerfScope perf_bind{g_perf.bind};
        for (int i = 0; i < 4; i++) stages.res[i] = BindTexture(s, i, stages);
    }
    // textures may have recorded copies that unbound the targets or moved them out of their target states
    if (bound_rt_ != draw_rt_ || bound_ds_ != draw_ds_) return BindTargets(s);
    if (bound_rt_) Transition(bound_rt_->res.Get(), bound_rt_->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    if (bound_ds_) Transition(bound_ds_->res.Get(), bound_ds_->state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    // a draw reading its own MSAA target made the one sample copy just now (Single), after BindTargets marked it
    // stale: it is stale again once this draws. Ghost Recon 2's glow is laid by a pass reading the frame; with nothing
    // drawn after it (Hide HUD) the frame was shown from the copy made before the glow, the bright parts a quarter
    // darker (F8, F9; user, 2026-11-27)
    if (bound_rt_) bound_rt_->one_fresh = false, bound_rt_->writes++;
    if (bound_ds_) bound_ds_->one_fresh = false, bound_ds_->writes++;
    return true;
}

constexpr uint64_t kPixelKeySalt = 0x9E3779B97F4A7C15ull;

// sets sh.ph and sh.ps_code, compiling the shader on a cache miss
void D3D12Backend::EnsurePixelShader(const PixelKey& pk, DrawShaders& sh) {
    // pixel shaders share the map with vertex shaders, the salt keeps their keys apart
    auto pit = shader_src_.find(sh.pkey ^ kPixelKeySalt);
    if (pit != shader_src_.end()) {
        sh.ph = pit->second;
        sh.ps_code = TakeShader(sh.ph);  // null while a worker still compiles it
        return;
    }
    sh.ps_code = CompileAsync(PixelHlsl(pk), "main", "ps_5_0", sh.ph);
    shader_src_[sh.pkey ^ kPixelKeySalt] = sh.ph;
}

constexpr uint64_t kGeneralVertexSalt = 0x47454E5600000000ull;  // "GENV"
constexpr uint64_t kGeneralPixelSalt = 0x47454E5000000000ull;   // "GENP"
// optimised, as the exact shaders (unoptimised its code was 50 KB and the driver took 110-200 ms a pipeline; the
// ~450 ms compile is once per PC, on a thread of its own: GeneralStage)
constexpr uint32_t kGeneralFlags = D3DCOMPILE_OPTIMIZATION_LEVEL1;

// a fixed function draw whose shaders or pipeline are still being made, drawn with the general shaders where its own
// are missing (a pipeline for them, waited for briefly when new: no shader compile, ~ms); null and why when not
ID3D12PipelineState* D3D12Backend::GeneralPipeline(const State& s, const Assembled& a, const DrawShaders& sh,
                                                   const PixelKey& pk, const char*& why) {
    // diagnostics: XBE_NO_GENERAL=1 turns them off (a test of what they change)
    static const bool off = [] {
        const char* v = std::getenv("XBE_NO_GENERAL");
        return v && *v == '1';
    }();
    if (off) return why = "turned off", nullptr;
    // a combiner pixel shader reads pc itself; a vertex program has no general form
    if (pk.programmable) return why = "a combiner pixel shader", nullptr;
    if (!sh.vs_code && sh.prog) return why = "a vertex program", nullptr;
    static const bool always = [] {  // XBE_GENERAL_ALWAYS=1 (Draw): the general ones wherever they can be
        const char* v = std::getenv("XBE_GENERAL_ALWAYS");
        return v && *v == '1';
    }();
    ID3DBlob* vs = always && !sh.prog ? nullptr : sh.vs_code;
    uint64_t vh = sh.vh;
    if (!vs) {
        uint64_t parts[2] = {uint64_t(a.regs) | uint64_t(a.pretransformed) << 16 | uint64_t(sh.quad) << 17, a.decode};
        uint64_t key = Hash(parts, sizeof(parts), kGeneralVertexSalt);
        auto it = shader_src_.find(key);
        if (it != shader_src_.end()) {
            vh = it->second;
            vs = TakeShader(vh);
        } else {
            std::string src = ReversedDepthHlsl(GeneralFixedVertexHlsl(a.regs, a.pretransformed, a.decode));
            vs = CompileAsync(sh.quad ? QuadHlsl(std::move(src)) : std::move(src), "main", "vs_5_0", vh, kGeneralFlags, true);
            shader_src_[key] = vh;
        }
    }
    ID3DBlob* ps = always ? nullptr : sh.ps_code;
    uint64_t ph = sh.ph;
    if (!ps) {
        PixelKey g = GeneralPixelKey(pk);
        uint64_t key = Hash(&g, sizeof(g), kGeneralPixelSalt);
        auto it = shader_src_.find(key);
        if (it != shader_src_.end()) {
            ph = it->second;
            ps = TakeShader(ph);
        } else {
            ps = CompileAsync(GeneralPixelHlsl(g), "main", "ps_5_0", ph, kGeneralFlags, true);
            shader_src_[key] = ph;
        }
    }
    if (!vs || !ps) return why = "being compiled", nullptr;
    PsoKey k;
    BuildPipelineKey(s, a, vh, ph, k);
    k.sprite = sh.sprite;
    auto from = std::chrono::steady_clock::now();
    ID3D12PipelineState* pso = EnsurePipeline(k, vs, ps);
    if (!pso) {  // the pipeline thread: a few ms, waited for up to a frame
        uint64_t h = Hash(&k, sizeof(k));
        // 16 ms a frame in all: several new pieces in one frame each waiting 16 ms made an 84 ms frame (2026-12-15)
        if (general_wait_frame_ != frame_) general_wait_frame_ = frame_, general_wait_left_ = std::chrono::milliseconds(16);
        auto until = from + general_wait_left_;
        for (;;) {
            {
                std::lock_guard l(async_lock_);
                if (pso_done_.count(h) || !pso_pending_.count(h)) break;
            }
            if (std::chrono::steady_clock::now() >= until) break;
            std::this_thread::yield();
        }
        general_wait_left_ -= std::min<std::chrono::steady_clock::duration>(general_wait_left_, std::chrono::steady_clock::now() - from);
        pso = EnsurePipeline(k, vs, ps);
    }
    if (!pso) why = "its pipeline being built";
    return pso;
}

void KeyBlend(const State& s, PsoKey& k) {
    k.blend = SimpleState(s, kMBlendEnable) != 0;
    if (k.blend) {
        k.src = SimpleState(s, kMSrcBlend);
        k.dst = SimpleState(s, kMDestBlend);
        k.op = SimpleState(s, kMBlendOp);
    }
    uint32_t cw = SimpleState(s, kMColorWriteEnable);
    // console ARGB bytes to D3D12 RGBA bits
    k.wmask = ((cw >> 16) & 1) | ((cw >> 8) & 1) << 1 | (cw & 1) << 2 | ((cw >> 24) & 1) << 3;
}

constexpr uint32_t kZUseW = 2;  // D3DZB_USEW

bool OffsetsPolygons(const State& s, Topology topology) {
    return topology == Topology::Triangles && SimpleState(s, kMSolidOffsetEnable);
}

// polygon offset slopes are per console pixel, an upscaled target's pixels are smaller
float HostSlopeScale(const State& s, const Target* ds) {
    return Bits(SimpleState(s, kMSlopeScale)) * (ds ? float(ds->w) / ds->gw : 1.0f);
}

void D3D12Backend::KeyDepthStencil(const State& s, const Assembled& a, PsoKey& k) {
    k.zen = s.rs[kRsZEnable] != 0;
    if (k.zen) {
        k.zwrite = SimpleState(s, kMZWriteEnable) != 0;
        k.zfunc = SimpleState(s, kMZFunc);
    }
    k.sten = s.rs[kRsStencilEnable] != 0;
    if (k.sten) {
        k.sfunc = SimpleState(s, kMStencilFunc);
        k.smask = SimpleState(s, kMStencilMask) & 0xFF;
        k.swmask = SimpleState(s, kMStencilWriteMask) & 0xFF;
        k.sfail = s.rs[kRsStencilFail];
        k.szfail = SimpleState(s, kMStencilZFail);
        k.spass = SimpleState(s, kMStencilPass);
    }
    // polygon offset: the slope here, toward the camera is up on reversed depth; the units are in ReversedDepthHlsl
    if (OffsetsPolygons(s, a.topology)) k.zslope = -HostSlopeScale(s, bound_ds_);
}

void KeyRasterizer(const State& s, const Assembled& a, PsoKey& k) {
    uint32_t cull = s.rs[kRsCullMode];
    k.cull = cull != 0 && a.topology == Topology::Triangles;
    k.ccw = cull == kCullCw;  // culling clockwise leaves counter clockwise as the front
    k.fill = s.rs[kRsFillMode];
}

void D3D12Backend::BuildPipelineKey(const State& s, const Assembled& a, uint64_t vh, uint64_t ph, PsoKey& k) {
    std::memset(&k, 0, sizeof(k));
    k.vs = vh;
    k.ps = ph;
    k.regs = a.regs;
    for (int r = 0; r < 16; r++) {
        if ((a.regs >> r) & 1) {
            const VertexElement& e = a.elements[size_t(r)];
            k.elements[r] = e.format | uint32_t(e.buffer) << 8 | uint32_t(e.offset) << 16;
        }
    }
    k.topo = uint32_t(a.topology);
    k.has_rt = bound_rt_ != nullptr;
    k.has_ds = bound_ds_ != nullptr;
    k.rtfmt = bound_rt_ ? bound_rt_->fmt : 0;
    k.samples = bound_rt_ ? bound_rt_->samples : bound_ds_ ? bound_ds_->samples : 1;
    KeyBlend(s, k);
    if (k.has_ds) KeyDepthStencil(s, a, k);
    KeyRasterizer(s, a, k);
}

// alpha test off: compare always, in Cmp() minus 1 terms like the enabled test
constexpr float kAlphaTestAlways = float(D3D12_COMPARISON_FUNC_ALWAYS - 1);

// D3DRS_FOGTABLEMODE values
constexpr uint32_t kFogTableNone = 0;
constexpr float kFogTableLinear = 3.0f;

// table mode none under a vertex program: oFog is the blend factor, passed on as linear fog from 1 to 0
void FillFogConstants(const State& s, bool vertex_program, DrawConstants& c) {
    if (s.fog_depth && vertex_program) {  // d3d::FogByDepth: mode 13, the vertex shader fogs by its clip w
        c.fog[0] = s.fog_depth_start;
        c.fog[1] = s.fog_depth_end;
        c.fog[2] = 0.0f;
        c.fog[3] = 13.0f;
        return;
    }
    if (!s.rs[kRsFogEnable]) return;
    if (vertex_program && s.rs[kRsFogTableMode] == kFogTableNone) {
        c.fog[0] = 1.0f;
        c.fog[1] = 0.0f;
        c.fog[2] = 0.0f;
        c.fog[3] = kFogTableLinear;
        return;
    }
    c.fog[0] = Bits(s.rs[kRsFogStart]);
    c.fog[1] = Bits(s.rs[kRsFogEnd]);
    c.fog[2] = Bits(s.rs[kRsFogDensity]);
    c.fog[3] = float(s.rs[kRsFogTableMode]);
}

void FillSurfaceConstants(const State& s, GuestExtent size, DrawConstants& c) {
    c.surf[0] = float(size.w);
    c.surf[1] = float(size.h);
    c.surf[2] = 1.0f / s.zscale;
    Color(s.fog_depth ? s.fog_depth_color : s.rs[kRsFogColor], c.fog_color);
    c.misc[0] = float(SimpleState(s, kMAlphaRef) & 0xFF);
    c.misc[1] = SimpleState(s, kMAlphaTestEnable) ? float(Cmp(SimpleState(s, kMAlphaFunc)) - 1) : kAlphaTestAlways;
    static const bool no_alpha_test = std::getenv("XBE_NO_ALPHATEST") != nullptr;  // diagnostics: alpha test off
    if (no_alpha_test) c.misc[1] = kAlphaTestAlways;
    c.misc[2] = float(Cmp(s.rs[kRsShadowFunc]) - 1);
    c.misc[3] = s.rs[kRsSpecularEnable] ? 1.0f : 0.0f;
}

void FillCombinerConstants(const State& s, DrawConstants& c) {
    for (int i = 0; i < 8; i++) {
        Color(SimpleState(s, kMPsConstant0 + i * 4), c.pc[i * 2]);
        Color(SimpleState(s, kMPsConstant1 + i * 4), c.pc[i * 2 + 1]);
    }
    Color(SimpleState(s, kMPsFinalConstant0), c.pc[16]);
    Color(SimpleState(s, kMPsFinalConstant1), c.pc[17]);
    Color(s.rs[kRsTextureFactor], c.tfactor);
}

constexpr float kGlowBoxTexels = 3.0f;  // console texels across the box each wide tap averages

void D3D12Backend::FillTexelConstants(int i, const TextureDesc& d, const DrawTextures& stages, DrawConstants& c) {
    c.texsize[i][0] = float(d.width);
    c.texsize[i][1] = float(d.height);
    if (!stages.rt[i]) return;
    float k = stages.k[i];
    // a 3 console texel box per tap keeps the console chain's glow width and brightness
    if (stages.wide[i] > 0) {
        float n = std::ceil(kGlowBoxTexels * stages.wide[i] * 0.5f);
        c.spread[i][0] = kGlowBoxTexels / (n * float(d.width) * k);
        c.spread[i][1] = kGlowBoxTexels / (n * float(d.height) * k);
        c.spread[i][2] = n;
    }
}

void D3D12Backend::FillTextureConstants(const State& s, const DrawShaders& sh, const DrawTextures& stages,
                                        DrawConstants& c) {
    for (int i = 0; i < 4; i++) {
        TextureDesc d;
        if (s.textures[size_t(i)] && Describe(s.textures[size_t(i)], d)) FillTexelConstants(i, d, stages, c);
        // a target a later stage takes as a direction is read at the host pixel under the one drawn (as its sampler,
        // StageSampler): the console's half pixel shift, ~1.5 host pixels at 3x, read the scene beside Rainbow Six
        // 3's steam normal map along its top and left edges, a dark outline (user, 2026-12-14)
        if (stages.rt[i]) c.rtshift[i] = s.ps && FeedsDependentStage(s, i) ? 0.0f : RenderTargetShift(s, sh);
        const auto& t = s.tss[size_t(i)];
        c.bump[i][0] = Bits(t[kTssBumpEnvMat00]);
        c.bump[i][1] = Bits(t[kTssBumpEnvMat01]);
        c.bump[i][2] = Bits(t[kTssBumpEnvMat10]);
        c.bump[i][3] = Bits(t[kTssBumpEnvMat11]);
        c.bumpl[i][0] = Bits(t[kTssBumpEnvLScale]);
        c.bumpl[i][1] = Bits(t[kTssBumpEnvLOffset]);
    }
}

void MatMul(const float* x, const float* y, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) {
            o[r * 4 + col] = x[r * 4] * y[col] + x[r * 4 + 1] * y[4 + col] + x[r * 4 + 2] * y[8 + col] +
                             x[r * 4 + 3] * y[12 + col];
        }
    }
}

// HLSL mul(row vector, matrix) with column major packing wants the transpose
void Transpose(const float* m, float* o) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) o[col * 4 + r] = m[r * 4 + col];
    }
}

void InverseTranspose3x3(const float* wv, float* n) {
    float det = wv[0] * (wv[5] * wv[10] - wv[6] * wv[9]) - wv[1] * (wv[4] * wv[10] - wv[6] * wv[8]) +
                wv[2] * (wv[4] * wv[9] - wv[5] * wv[8]);
    float id = det != 0 ? 1.0f / det : 0.0f;
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 3; col++) {
            int r1 = (r + 1) % 3;
            int r2 = (r + 2) % 3;
            int c1 = (col + 1) % 3;
            int c2 = (col + 2) % 3;
            n[r * 4 + col] = (wv[r1 * 4 + c1] * wv[r2 * 4 + c2] - wv[r1 * 4 + c2] * wv[r2 * 4 + c1]) * id;
        }
    }
}

// D3DTRANSFORMSTATETYPE indices into s.transforms
constexpr size_t kTsView = 2;
constexpr size_t kTsProjection = 3;
constexpr size_t kTsTexture0 = 16;
constexpr size_t kTsWorld = 256;

// the running draw's place as a 2D canvas, from Draw
screen2d::Canvas g_canvas = screen2d::Canvas::Not;
// GameInfo::canvas_shift's move for the running draw (clip space), applied after the canvas narrowing
bool g_shift = false;
float g_shift_x = 0, g_shift_y = 0;

// Flicker log (settings.toml flicker_log, off by default; user 2026-12-13: textures and the weapon flicker now and then
// in play, in both games). Each 3D draw (not a 2D canvas) is a piece, its stage 0 texture's key and vertex count. A
// piece drawn in each of kSteady frames running that is then missing for 1..kGap frames and comes back is logged
// ("flicker: piece ..."), with the camera's change over the gap (the frame's view: the first fixed function 3D draw's)
// and how many other steady pieces were missing that frame. The game's own culling drops pieces as the view moves, so
// lines with the camera still are what to look at (most of a first mission's lines were with it moving, 2026-12-13);
// they and the moving ones are capped apart. A piece drawn through a projection other than the view's (a first
// person weapon) is marked. Most of the view missing for 1..kGap frames is one line ("flicker: most of the view").
// Longer gaps (loads, menus) are left out. It sees only pieces not drawn, not ones drawn wrong
namespace flicker {
constexpr uint32_t kSteady = 20, kGap = 6;
constexpr int kStillLines = 300, kMovingLines = 60, kViewLines = 60;
struct Piece {
    uint64_t texture = 0;
    uint32_t vertices = 0, last = 0, streak = 0;
    uint16_t logged = 0;
    bool own_projection = false;
    uint32_t issued[8] = {};  // the frame (by frame & 7) the game asked for it, and where this renderer stopped it then
    uint8_t stopped[8] = {};
};
// where a draw stopped in D3D12Backend::Draw (DrawScope); kDrawn it was drawn
enum Stage : uint8_t { kDrawn, kDepthCopy, kAssembly, kHidden, kTargets, kTextures, kShaders, kPipeline };
const char* const kStageNames[] = {"drawn", "depth copy", "assembly failed", "hidden 2D", "targets not bound",
                                   "textures not bound", "no shaders", "no pipeline"};
struct Camera {
    float view[16] = {}, projection[16] = {};
    bool set = false;
};
struct ViewSeen {
    float view[16];
    uint32_t count;
};
ViewSeen g_view_seen[4];  // this frame's views and how many draws used each
int g_views_n = 0;
bool g_view_known[8] = {};  // by frame & 7: its camera view picked
std::unordered_map<uint64_t, Piece> g_pieces;
uint32_t g_frame = 1;
uint32_t g_missing[8] = {}, g_steady[8] = {};  // per frame, by frame & 7
Camera g_camera[8];
uint32_t g_bulk_from = 0, g_bulk_missing = 0, g_bulk_steady = 0, g_bulk_asked = 0;
int g_still = 0, g_moving = 0, g_views = 0;
bool g_on = false;  // latched each frame from the setting

// the camera's change from frame a to b: the largest rotation entry's and the largest translation's
bool Moved(uint32_t a, uint32_t b, float& turn, float& move) {
    const Camera &x = g_camera[a & 7], &y = g_camera[b & 7];
    turn = move = 0;
    if (!g_view_known[a & 7] || !g_view_known[b & 7]) return true;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++) turn = std::max(turn, std::fabs(x.view[r * 4 + c] - y.view[r * 4 + c]));
    for (int c = 0; c < 3; c++) move = std::max(move, std::fabs(x.view[12 + c] - y.view[12 + c]));
    return turn > 0.01f || move > 2.0f;
}

// a draw the game asked for (key: texture, primitive and count) and where it stopped; view and projection its fixed
// function transforms when drawn as 3D (null for a vertex program's or a 2D canvas)
// DIAGNOSTIC (2026-12-14, the weapon flicking under night vision with nothing logged): for 120 frames after F9 (its
// trace), each frame's draws of 500+ vertices on one line: texture, vertices, fixed function or a program, where it stopped
int g_f9_frames = 0;
std::string g_f9_line;
uint32_t g_note_samples = 0;  // set by D3D12Backend::Draw for the draw ending: its target's MSAA samples (0 unknown)
bool g_note_stood_in = false;  // and drawn through a stand-in pipeline

void Outcome(uint64_t texture, uint32_t prim, uint32_t vertices, Stage stage, const float* view, const float* projection) {
    if (!g_on || !texture) return;
    if (g_f9_frames && vertices >= 30) {  // every draw but the smallest (sprites, flashes)
        char b[96];
        std::snprintf(b, sizeof b, " %016llX/%u/%s/%ux/%s%s", (unsigned long long)texture, vertices, view ? "ff" : "prog",
                      g_note_samples, kStageNames[stage], g_note_stood_in ? "+standin" : "");
        g_f9_line += b;
    }
    g_note_samples = 0;
    g_note_stood_in = false;
    Piece& q = g_pieces[texture ^ ((uint64_t(prim) << 32 | vertices) * 0x9E3779B97F4A7C15ull)];
    q.issued[g_frame & 7] = g_frame;
    q.stopped[g_frame & 7] = stage;
    if (stage != kDrawn) return;
    Camera& cam = g_camera[g_frame & 7];  // its projection: the first 3D draw's (for own_projection)
    bool identity = view && view[0] == 1 && view[5] == 1 && view[10] == 1 && view[12] == 0 && view[13] == 0 && view[14] == 0;
    if (view && projection && !identity) {
        if (!cam.set) {
            std::memcpy(cam.projection, projection, sizeof cam.projection);
            cam.set = true;
        }
        // the frame's camera: the view most of its draws use (the first draw's was not the world's: "still" while
        // the pawn walked hundreds of units, 2026-12-13), picked in EndFrame
        int i = 0;
        while (i < g_views_n && std::memcmp(g_view_seen[i].view, view, sizeof g_view_seen[i].view)) i++;
        if (i < g_views_n) g_view_seen[i].count++;
        else if (g_views_n < 4) std::memcpy(g_view_seen[g_views_n].view, view, sizeof g_view_seen[0].view), g_view_seen[g_views_n++].count = 1;
    }
    Piece& p = q;
    if (projection && cam.set &&
        (std::fabs(projection[0] - cam.projection[0]) > 0.01f * std::fabs(cam.projection[0]) ||
         std::fabs(projection[14] - cam.projection[14]) > 0.01f * std::fabs(cam.projection[14])))
        p.own_projection = true;
    if (p.last == g_frame) return;
    if (!p.texture) p.texture = texture, p.vertices = vertices;
    uint32_t gap = p.last ? g_frame - p.last - 1 : 0;
    if (p.last && gap == 0) {
        p.streak++;
    } else {
        uint32_t from = p.last + 1;
        // a first person piece (the weapon, the hands): any gap to 10 s, its own lines (weapon gone for longer than kGap
        // frames was not logged: user F9 presses with nothing near, 2026-12-13)
        static int weapon_lines = 0;
        if (p.own_projection && p.vertices >= 100 && p.streak >= kSteady && gap >= 1 && gap <= 600 && weapon_lines < 150) {  // a model, not a flash or sprite
            weapon_lines++;
            float turn, move;
            bool moved = Moved(p.last, g_frame - 1, turn, move);
            std::string why;
            for (uint32_t f = from; f < g_frame && f < from + 8; f++)
                why += std::string(why.empty() ? "" : ", ") + (p.issued[f & 7] == f ? kStageNames[p.stopped[f & 7]] : "not asked for");
            LOGR("flicker: first person piece %016llX, %u vertices, not drawn for %u frame(s) from frame %u, camera %s "
                 "(turn %.3f, move %.1f), %u of %u steady pieces missing then; first missing frames: %s",
                 (unsigned long long)p.texture, p.vertices, gap, from, moved ? "moving" : "still", turn, move,
                 g_missing[from & 7], g_steady[from & 7], why.c_str());
        } else
        if (p.streak >= kSteady && gap >= 1 && gap <= kGap && p.logged < 4) {
            uint32_t m = g_missing[from & 7], s = g_steady[from & 7];
            float turn, move;
            bool moved = Moved(p.last, g_frame - 1, turn, move);  // to the last missing frame (this one's view is not picked yet)
            int& count = moved ? g_moving : g_still;
            if (m * 2 <= s && count < (moved ? kMovingLines : kStillLines)) {  // most of the view: its own line
                p.logged++;
                count++;
                std::string why;  // each missing frame: the game did not ask for it, or where this renderer stopped it
                for (uint32_t f = from; f < g_frame; f++)
                    why += std::string(why.empty() ? "" : ", ") + (p.issued[f & 7] == f ? kStageNames[p.stopped[f & 7]] : "not asked for");
                LOGR("flicker: piece texture %016llX, %u vertices%s, not drawn for %u frame(s) from frame %u, camera %s "
                     "(turn %.3f, move %.1f), %u of %u steady pieces missing then; missing frames: %s%s",
                     (unsigned long long)p.texture, p.vertices, p.own_projection ? ", own projection (first person?)" : "",
                     gap, from, moved ? "moving" : "still", turn, move, m, s, why.c_str(), p.logged == 4 ? "; no more lines for it" : "");
                if (count == (moved ? kMovingLines : kStillLines))
                    LOGR("flicker: %d lines with the camera %s, no more of those this run", count, moved ? "moving" : "still");
            }
        }
        p.streak = 1;
    }
    p.last = g_frame;
}

// one draw from D3D12Backend::Draw's start: where it stops is set as it goes, told to Outcome at its end
struct DrawScope {
    uint64_t texture = 0;
    uint32_t prim = 0, count = 0;
    Stage stage = kDepthCopy;
    bool three_d = true;  // cleared once it is classed as 2D
    const float *view = nullptr, *projection = nullptr;
    ~DrawScope() {
        if (g_on && three_d) Outcome(texture, prim, count, stage, view, projection);
    }
};

void EndFrame() {
    {
        static bool was = false;
        bool tracing = screen2d::Tracing();
        if (g_f9_frames) {
            LOGR("flicker: F9 frame %u, draws (texture/vertices/kind/MSAA/outcome):%s", g_frame, g_f9_line.empty() ? " none" : g_f9_line.c_str());
            g_f9_frames--;
        }
        if (tracing && !was) g_f9_frames = 120;
        was = tracing;
        g_f9_line.clear();
    }
    if (g_on) {
        int best = -1;  // the frame's camera: its most used view
        for (int i = 0; i < g_views_n; i++)
            if (best < 0 || g_view_seen[i].count > g_view_seen[best].count) best = i;
        g_view_known[g_frame & 7] = best >= 0;
        if (best >= 0) std::memcpy(g_camera[g_frame & 7].view, g_view_seen[best].view, sizeof g_camera[0].view);
        g_views_n = 0;
        uint32_t steady = 0, missing = 0, asked = 0;  // asked: missing, but the game asked for it (this renderer stopped it)
        for (const auto& [k, p] : g_pieces) {
            if (p.streak < kSteady) continue;
            if (p.last == g_frame) steady++;
            else if (p.last + 1 == g_frame) steady++, missing++, asked += p.issued[g_frame & 7] == g_frame;
        }
        g_missing[g_frame & 7] = missing;
        g_steady[g_frame & 7] = steady;
        bool bulk = steady >= 20 && missing * 2 > steady;
        if (bulk && !g_bulk_from) {
            g_bulk_from = g_frame, g_bulk_missing = missing, g_bulk_steady = steady, g_bulk_asked = asked;
        } else if (!bulk && g_bulk_from) {
            // back after a few frames: the whole view flickered (a long gap is a load or a menu: left out)
            uint32_t frames = g_frame - g_bulk_from;
            float turn, move;
            bool moved = Moved(g_bulk_from - 1, g_bulk_from, turn, move);
            if (frames <= kGap && g_views < kViewLines) {
                g_views++;
                LOGR("flicker: most of the view (%u of %u steady pieces) not drawn for %u frame(s) from frame %u, camera "
                     "%s (turn %.3f, move %.1f); of those the game asked for %u (this renderer stopped them)",
                     g_bulk_missing, g_bulk_steady, frames, g_bulk_from, moved ? "moving" : "still", turn, move, g_bulk_asked);
            }
            g_bulk_from = 0;
        }
        if ((g_frame & 1023) == 0)  // pieces not seen for a while forgotten
            for (auto it = g_pieces.begin(); it != g_pieces.end();)
                it = it->second.last + 1024 < g_frame ? g_pieces.erase(it) : std::next(it);
    }
    bool on = app::Get().flicker_log;
    if (on != g_on) {
        LOGR("flicker: log %s", on ? "on (steady pieces missing a few frames are logged)" : "off");
        g_pieces.clear();
        g_bulk_from = 0;
    }
    g_on = on;
    g_frame++;
    g_camera[g_frame & 7].set = false;
    g_view_known[g_frame & 7] = false;
}
}  // namespace flicker

void FillTransformConstants(const State& s, GuestExtent size, DrawConstants& c) {
    uint32_t gw = size.w;
    uint32_t gh = size.h;
    // world, view, projection, then the viewport inside the target
    float wv[16];
    float wvp[16];
    MatMul(s.transforms[kTsWorld].data(), s.transforms[kTsView].data(), wv);
    MatMul(wv, s.transforms[kTsProjection].data(), wvp);
    const auto& v = s.viewport;
    float sx = float(v.w) / gw;
    float sy = float(v.h) / gh;
    float ox = (2.0f * v.x + v.w) / gw - 1;
    float oy = 1 - (2.0f * v.y + v.h) / gh;
    float vpm[16] = {sx, 0, 0, 0, 0, sy, 0, 0, 0, 0, v.max_z - v.min_z, 0, ox, oy, v.min_z, 1};
    float full[16];
    MatMul(wvp, vpm, full);
    if (g_canvas == screen2d::Canvas::Left || g_canvas == screen2d::Canvas::Centre || g_canvas == screen2d::Canvas::Right)
        screen2d::Narrow(g_canvas, full);
    if (g_shift)
        for (int r = 0; r < 4; r++) {
            full[r * 4 + 0] += g_shift_x * full[r * 4 + 3];
            full[r * 4 + 1] += g_shift_y * full[r * 4 + 3];
        }
    Transpose(full, c.wvp);
    Transpose(wv, c.wv);
    // normals take the inverse transpose of the upper 3x3
    float n[16] = {};
    InverseTranspose3x3(wv, n);
    Transpose(n, c.wvn);
    for (int t = 0; t < 4; t++) Transpose(s.transforms[kTsTexture0 + size_t(t)].data(), c.tm[t]);
}

// D3DLIGHT8 as floats: Type, Diffuse[4], Specular[4], Ambient[4], Position[3], Direction[3], Range, Falloff,
// Attenuation0 to 2, Theta, Phi
constexpr int kLightFloats = 26;
constexpr int kLightDiffuse = 1;
constexpr int kLightSpecular = 5;
constexpr int kLightAmbient = 9;
constexpr int kLightPosition = 13;
constexpr int kLightDirection = 16;
constexpr int kLightRange = 19;
constexpr int kLightFalloff = 20;
constexpr int kLightAttenuation0 = 21;
constexpr int kLightAttenuation1 = 22;
constexpr int kLightAttenuation2 = 23;
constexpr int kLightTheta = 24;
constexpr int kLightPhi = 25;

void LightToView(const std::array<uint32_t, kLightFloats>& l, const float* vm, float (&o)[7][4]) {
    float f[kLightFloats];
    std::memcpy(f, l.data(), sizeof(f));
    for (int j = 0; j < 4; j++) {
        o[0][j] = f[kLightDiffuse + j];
        o[1][j] = f[kLightSpecular + j];
        o[2][j] = f[kLightAmbient + j];
    }
    const float* pos = f + kLightPosition;
    const float* dir = f + kLightDirection;
    for (int j = 0; j < 3; j++) {
        o[3][j] = pos[0] * vm[j] + pos[1] * vm[4 + j] + pos[2] * vm[8 + j] + vm[12 + j];
        o[4][j] = dir[0] * vm[j] + dir[1] * vm[4 + j] + dir[2] * vm[8 + j];
    }
    o[3][3] = f[kLightRange];
    o[4][3] = f[kLightFalloff];
    o[5][0] = f[kLightAttenuation0];
    o[5][1] = f[kLightAttenuation1];
    o[5][2] = f[kLightAttenuation2];
    o[6][0] = std::cos(f[kLightTheta] * 0.5f);
    o[6][1] = std::cos(f[kLightPhi] * 0.5f);
}

void FillLightConstants(const State& s, const FixedKey& fk, DrawConstants& c) {
    std::memcpy(c.mat, s.material.data(), sizeof(float) * 16);
    c.mat[4][0] = s.material[16];
    Color(s.rs[kRsAmbient], c.amb);
    // lights to view space
    const float* vm = s.transforms[kTsView].data();
    for (int i = 0; i < 8; i++) {
        if (!((fk.types >> (i * 2)) & 3)) continue;
        LightToView(s.lights[size_t(i)], vm, c.lt[i]);
    }
}

// a w buffer's clip range in the units of a draw's clip w
struct WRange {
    float near_w;
    float far_w;
};

// the projection's near and far clip w as D3DDevice_SetTransform finds them
WRange ProjectionWRange(const float* m) {
    float m33 = m[10];
    float m34 = m[11];
    float m43 = m[14];
    float m44 = m[15];
    if (m33 == m34 || m33 == 0) return {0, 1};
    return {m44 - m43 / m33 * m34, (m44 - m43) / (m33 - m34) * m34 + m44};
}

// NV097_SET_CLIP_MIN and MAX in buffer units, sent by D3DDevice_SetDepthClipPlanes
constexpr uint32_t kMClipMin = 0x394;
constexpr uint32_t kMClipMax = 0x398;
constexpr float kFallbackNear = 1.0f / 65536;  // of the far w, when no range is known

// near over far of the last fixed function w buffer range (its projection's), 0 none seen yet
float g_fixed_near_ratio = 0;

// Fixed function clip w is the host's view depth over the projection's range; a program's is in buffer units up to
// zscale, its near end the clip minimum the title sent. With no minimum sent, a program's near end keeps the fixed
// function's ratio to the far end: the reversed depth k (far / w - 1), k = near / (far - near), is then the same for
// both at the same distance (a program's w is the view depth scaled by zscale / far, which the ratio cancels).
// Rainbow Six 3 draws the world fixed function (1 to 12808) and its characters by a program with no clip range: at
// far / 65536 their depth came out about five times as far as the world's at the same distance, and the teammates
// were hidden behind the floor and walls they stood in front of, their weapons alone showing (user, 2026-12-07)
WRange DrawWRange(const State& s, bool program) {
    WRange r{0, s.zscale};
    if (!program) {
        r = ProjectionWRange(s.transforms[kTsProjection].data());
        if (r.near_w > 0 && r.near_w < r.far_w) g_fixed_near_ratio = r.near_w / r.far_w;
    } else if (SimpleState(s, kMClipMax)) {
        r.near_w = Bits(SimpleState(s, kMClipMin));
    }
    if (program && r.near_w <= 0 && g_fixed_near_ratio > 0) r.near_w = r.far_w * g_fixed_near_ratio;
    if (r.near_w <= 0 || r.near_w >= r.far_w) r.near_w = r.far_w * kFallbackNear;
    return r;
}

// ReversedDepthHlsl's zparams: x the w buffer's scale (0 for a z buffer), y its far w, z the polygon offset in units of
// the clip w for a w buffer, of depth for a z buffer
void D3D12Backend::FillDepthConstants(const State& s, const DrawShaders& sh, const PsoKey& k, DrawConstants& c) const {
    bool offset = OffsetsPolygons(s, Topology(k.topo));
    float units = offset ? Bits(SimpleState(s, kMDepthOffset)) : 0;
    if (s.rs[kRsZEnable] != kZUseW) {
        c.zparams[2] = units / s.zscale;
        return;
    }
    WRange r = DrawWRange(s, sh.prog);
    c.zparams[0] = r.near_w / (r.far_w - r.near_w);
    c.zparams[1] = r.far_w;
    c.zparams[2] = sh.prog ? units : units * r.far_w / s.zscale;
}

// a fresh copy of the draw's vertex constants, kept as the last upload
uint8_t* D3D12Backend::UploadVertexConstants(const State& s) {
    Alloc vc = Upload(sizeof(s.vsc), 256);
    std::memcpy(vc.cpu, s.vsc.data(), sizeof(s.vsc));
    std::memcpy(last_vsc_.data(), s.vsc.data(), sizeof(s.vsc));
    last_vsc_gpu_ = vc.gpu;
    return vc.cpu;
}

void D3D12Backend::UploadConstants(const State& s, const DrawShaders& sh, const PsoKey& k, const DrawTextures& stages,
                                   GuestExtent size, DrawConstants& c) {
    // the extension edits the uploaded copy, so its draws always get their own
    bool same = !ext_ && last_vsc_gpu_ && !std::memcmp(last_vsc_.data(), s.vsc.data(), sizeof(s.vsc));
    uint8_t* vsc = same ? nullptr : UploadVertexConstants(s);
    FillSurfaceConstants(s, size, c);
    // points: host pixels per console pixel, also keeps them off the far edge pull out of screen passes
    if (k.topo == uint32_t(Topology::Points) || k.topo == uint32_t(Topology::Lines)) c.surf[3] = TargetScale();
    FillFogConstants(s, sh.prog, c);
    FillCombinerConstants(s, c);
    if (general_pk_) PackGeneralConstants(*general_pk_, sh.fk, c.pc);  // a draw with the general shaders
    if (ext_) ext_->Constants(reinterpret_cast<float(*)[4]>(vsc), c.ext, bound_rt_, k.blend ? k.src : 1);
    FillDepthConstants(s, sh, k, c);
    // ambient occlusion reads the scene's depth as the world's draws wrote it: a w buffer's scale, or a z buffer
    if (k.zen && k.zwrite && bound_ds_ && bound_ds_->gw == guest_w_ && bound_ds_->gh == guest_h_) {
        // the fixed function draws' range over a program's: Rainbow Six 3 draws its world fixed function (w 1 to
        // 12808) and its characters by a program, whose w is in buffer units (far 2^24, DrawWRange). The view's last
        // depth writing draw a character (a body, the gas tank near), AO read the world 1310 times as far and its
        // occlusion went from the whole view (user, 2026-12-11: far w 12808 against 1.67772e+07)
        if (!sh.prog || !scene_w_fixed_) {
            scene_w_buffer_ = s.rs[kRsZEnable] == kZUseW && c.zparams[0] > 0;
            scene_w_scale_ = c.zparams[0];
            scene_far_w_ = c.zparams[1];
            scene_w_fixed_ = !sh.prog;
        }
        // and fades where the world's draws are fogged: their fog by distance (start, end, density, mode), or the
        // vertex program's own fog, which leaves no distances to fade by
        if (s.rs[kRsFogEnable]) {
            // A program's own fog leaves no distances unless the game names where its range is (GameInfo::
            // ao_program_fog): then linear by distance from the camera (mode 4 for the AO shader)
            int reg = app::kGame.ao_program_fog;
            if (sh.prog && s.rs[kRsFogTableMode] == kFogTableNone) {
                scene_program_fog_ = true;
                // only from solid draws (not blended, not alpha tested): Ghost Recon 2's grass program holds its own
                // fade (x, 2x) there, and drawn last before the occlusion it set the range each frame (414, 207, 142,
                // 110 m ...): the sky past the real fog's end was darkened in some frames (F8; user, 2026-11-26)
                bool solid = !SimpleState(s, kMBlendEnable) && !SimpleState(s, kMAlphaTestEnable);
                if (solid && reg >= 0 && reg < 192) {
                    const float* r = s.vsc[reg].data();
                    if (r[0] >= 0 && r[1] > r[0]) {
                        scene_fog_[0] = r[0];
                        scene_fog_[1] = r[1];
                        scene_fog_[2] = 0;
                        scene_fog_[3] = 4;
                    }
                }
            } else std::copy(std::begin(c.fog), std::end(c.fog), std::begin(scene_fog_));
        }
    }
    FillTextureConstants(s, sh, stages, c);
    if (sh.fixed_transform) {
        FillTransformConstants(s, size, c);
        FillLightConstants(s, sh.fk, c);
    } else if (g_canvas == screen2d::Canvas::Left || g_canvas == screen2d::Canvas::Centre || g_canvas == screen2d::Canvas::Tag ||
               g_canvas == screen2d::Canvas::Right) {
        // a screen space program's 2D (screen2d::ProgramCanvas): narrowed in the program's epilogue, x' = k x + (e - k) a w
        // (k app::Narrow, a the anchor, e how far out a side anchor sits: app::HudExtent, 1 for the rest)
        bool side = g_canvas == screen2d::Canvas::Left || g_canvas == screen2d::Canvas::Right;
        c.canvas[0] = app::Narrow();
        c.canvas[1] = g_canvas == screen2d::Canvas::Left    ? -1.0f
                      : g_canvas == screen2d::Canvas::Right ? 1.0f
                      : g_canvas == screen2d::Canvas::Tag   ? screen2d::TagPivot()  // its own middle: placed, 4:3
                                                            : 0.0f;
        c.canvas[2] = 1;
        c.canvas[3] = side ? app::HudExtent() : 1.0f;
    } else if (g_canvas == screen2d::Canvas::Spread) {
        // a layer over the whole screen: its own pictures (the scope's ring mask) read 4:3 in the middle; render
        // target reads (the frame's copies, its effects) and linear textures (coordinates in texels) as they are
        // only stages the pixel shader reads with their own coordinates (a program's texture mode 1, project2d; the
        // fixed function's enabled stages): a frame copy's stale textures in unread stages carry no coordinates, and
        // spread as outside 4:3 they turned its whole pass black (user, 2026-11-19)
        auto reads = [&](int i) {
            constexpr uint32_t kProject2d = 1, kProject3d = 2, kTopDisable = 1;
            if (s.ps) {
                uint32_t mode = (s.rs[kRsPsTextureModes] >> (i * 5)) & 0x1F;  // as MakePixelKey reads them
                return mode == kProject2d || mode == kProject3d;
            }
            for (int j = 0; j <= i; j++)
                if (s.tss[size_t(j)][kTssColorOp] == kTopDisable) return false;
            return true;
        };
        uint32_t mask = 0;
        for (int i = 0; i < 4; i++)
            if (stages.res[i] && !(stages.info[i].flags & kTexTarget) && !stages.info[i].rect && reads(i)) mask |= 1u << i;
        // diagnostics: XBE_NO_SPREAD=1 leaves such layers as drawn (a test of what the spread changes)
        static const bool no_spread = [] {
            const char* v = std::getenv("XBE_NO_SPREAD");
            return v && *v == '1';
        }();
        if (no_spread) mask = 0;
        // one picture of its own in stage 0 alone (the scope's picture: ring, arc and ticks, pieces of one sheet):
        // narrowed as shapes about the middle instead, its edges held at the screen's (the epilogue). Spread, a frame
        // whose box missed screen2d's rule for it (sway, zoom) read the ticks from elsewhere in the sheet: a dot
        // blipped by the reticle (user, 2026-11-19). The frame's mixes of several pictures (the vignette) stay spread
        if (mask == 1) {
            g_canvas = screen2d::Canvas::Centre;
            c.canvas[0] = app::Narrow();
            c.canvas[1] = 0;
            c.canvas[2] = 1;
            c.canvas[3] = 1;
            mask = 0;
        } else if (!mask) {
            g_canvas = screen2d::Canvas::Keep;
        } else {
            c.canvas[0] = app::Narrow();
            c.canvas[1] = float(bound_rt_ ? bound_rt_->w : 0);  // the pixel shader's screen middle, host pixels
            c.canvas[2] = 2;
            c.canvas[3] = float(mask);
            if (!bound_rt_) g_canvas = screen2d::Canvas::Keep, c.canvas[2] = 0;
            {  // each kind of spread layer once (its stage pictures and mask): which passes the spread takes in
                static std::set<uint64_t> seen;
                uint64_t key = mask;
                for (int i = 0; i < 4; i++) key = key * 1000003u ^ (s.textures[i] ? kernel::R32(s.textures[i] + 4) : 0);
                if (seen.size() < 40 && seen.insert(key).second)
                    LOGR("2d: spread layer, stages %X: textures %08X %08X %08X %08X modes %08X", mask,
                         s.textures[0] ? kernel::R32(s.textures[0] + 4) : 0, s.textures[1] ? kernel::R32(s.textures[1] + 4) : 0,
                         s.textures[2] ? kernel::R32(s.textures[2] + 4) : 0, s.textures[3] ? kernel::R32(s.textures[3] + 4) : 0,
                         s.rs[kRsPsTextureModes]);
            }
        }
    }
    if (!last_dc_gpu_ || std::memcmp(&last_dc_, &c, sizeof(c))) {
        Alloc dc = Upload(sizeof(DrawConstants), 256);
        std::memcpy(dc.cpu, &c, sizeof(c));
        last_dc_ = c;
        last_dc_gpu_ = dc.gpu;
    }
    if (last_vsc_gpu_ != binds_.vsc) cl_->SetGraphicsRootConstantBufferView(0, last_vsc_gpu_);
    if (last_dc_gpu_ != binds_.dc) cl_->SetGraphicsRootConstantBufferView(1, last_dc_gpu_);
    binds_.vsc = last_vsc_gpu_;
    binds_.dc = last_dc_gpu_;
}

void D3D12Backend::CaptureTextures(const State& s, const DrawTextures& stages) {
    for (int i = 0; i < 4; i++) {
        ID3D12Resource* res = stages.res[i];
        TextureDesc d;
        if (!s.textures[size_t(i)] || !Describe(s.textures[size_t(i)], d)) continue;
        bool tg = targets_.count(SizedTargetKey(d.data, Format(d.format).depth, d.width, d.height));
        fprintf(cap_, " | t%d %08X fmt %X %ux%u%s%s", i, d.data, d.format, d.width, d.height, tg ? " target" : "",
                res ? "" : " unbound");
        // its bytes in memory, hashed: a texture the game rewrites each frame shows a new hash per frame (Rainbow Six
        // 3's steam haze still, 2026-12-14)
        if (!tg) fprintf(cap_, " mem %016llX", (unsigned long long)Hash(kernel::HostPtr(d.data), LevelSize(d, 0)));
        if (res && !tg && stages.info[i].kind == kTex2D && cap_seen_.insert(d.data).second) {
            cap_tex_.push_back({res, stages.sv[i].Format, d.data, d.width, d.height});
        }
    }
}

// s.vsc holds the 192 vertex shader constants in hardware order: D3D register + 96
constexpr int kVsConstants = 192;
constexpr int kVsConstantBias = 96;

void D3D12Backend::CaptureInputs(const State& s, const Assembled& a, const DrawConstants& c) {
    fprintf(cap_, "\n     verts");
    uint32_t n = 0;
    for (int r = 0; r < 16; r++) n += (a.regs >> r) & 1;
    for (size_t v = 0; v < std::min<size_t>(4, n ? a.vertices.size() / (n * 4) : 0); v++) {
        fprintf(cap_, " [");
        for (uint32_t k = 0; k < n * 4; k++) fprintf(cap_, " %g", a.vertices[v * n * 4 + k]);
        fprintf(cap_, " ]");
    }
    // vertices read from the game's buffers: the texture coordinates (v9..v12) of the first 4 as floats (the steam
    // haze's FLOAT4 coordinate and its scrolling texture matrix, 2026-12-14)
    if (a.vertices.empty()) {
        for (int r = 9; r < 13; r++) {
            if (!((a.regs >> r) & 1)) continue;
            const VertexElement& e = a.elements[size_t(r)];
            const VertexBuffer& b = a.buffers[e.buffer];
            fprintf(cap_, " | v%d fmt %X:", r, e.format);
            for (uint32_t v = 0; v < 4; v++) {
                int64_t i = int64_t(a.base_vertex) + v;
                size_t at = size_t(i) * b.stride + e.offset;
                if (i < 0 || !b.src || at + 16 > b.bytes) break;
                float f[4];
                std::memcpy(f, b.src + at, 16);
                fprintf(cap_, " (%g %g %g %g)", f[0], f[1], f[2], f[3]);
            }
        }
    }
    for (int r = 0; r < kVsConstants; r++) {
        const auto& v = s.vsc[r];
        if (v[0] || v[1] || v[2] || v[3]) {
            fprintf(cap_, "\n     c%d %g %g %g %g", r - kVsConstantBias, v[0], v[1], v[2], v[3]);
        }
    }
    fprintf(cap_, "\n     pc");
    for (size_t r = 0; r < std::size(c.pc); r++) {
        fprintf(cap_, " (%.3f %.3f %.3f %.3f)", c.pc[r][0], c.pc[r][1], c.pc[r][2], c.pc[r][3]);
    }
}

// the draw's line: its state, then its textures
void D3D12Backend::CaptureDraw(const State& s, uint32_t prim, uint32_t count, const PsoKey& k, const DrawConstants& c,
                               const DrawTextures& stages) {
    fprintf(cap_,
            "%04u draw rt %08X ds %08X prim %u count %u vs %08X ps %08X blend %u %X %X zen %u %X zwrite %u "
            "zbias %d %.2f cull %u cw %X c0 %.3f %.3f %.3f %.3f",
            cap_i_++, s.rt.data, bound_ds_ ? s.zs.data : 0, prim, count, s.vs_handle, s.ps ? s.ps->handle : 0, k.blend,
            k.src, k.dst, k.zen, k.zfunc, k.zwrite, k.zbias, k.zslope, k.cull, k.wmask, c.pc[0][0], c.pc[0][1],
            c.pc[0][2], c.pc[0][3]);
    // the declared texture coordinate types (v9..v12), for a texture transform's padding
    if (s.vs && IsShaderHandle(s.vs_handle))
        fprintf(cap_, " tctypes %02X %02X %02X %02X", s.vs->inputs[9].type, s.vs->inputs[10].type, s.vs->inputs[11].type,
                s.vs->inputs[12].type);
    // the texture matrices not identity, rows (2026-12-14: what moves the steam haze)
    for (int t = 0; t < 4; t++) {
        const float* m = c.tm[t];
        bool id = true;
        for (int i = 0; i < 16; i++) id = id && m[i] == ((i % 5) == 0 ? 1.0f : 0.0f);
        if (!id)
            fprintf(cap_, " tm%d [%g %g %g %g | %g %g %g %g | %g %g %g %g]", t, m[0], m[1], m[2], m[3], m[4], m[5], m[6], m[7],
                    m[8], m[9], m[10], m[11]);
    }
    CaptureTextures(s, stages);
}

// small draws: their inputs and constants; then ends the draw's line
void D3D12Backend::EndDrawCapture(const State& s, const Assembled& a, uint32_t count, const DrawConstants& c) {
    {
        // the first vertex's position (register 0 as 3 floats) through the fixed function transform, as clip x y z w
        // and z / w (Rainbow Six 3's Special Features menu drawn on some frames only, 2026-12-08)
        uint32_t v = 0;
        if (a.index_src && a.index_count)
            v = a.index16 ? static_cast<const uint16_t*>(a.index_src)[0] : static_cast<const uint32_t*>(a.index_src)[0];
        v = uint32_t(int32_t(v) + a.base_vertex);
        float p[4] = {0, 0, 0, 1};
        bool have = false;
        uint32_t n = 0;
        for (int r = 0; r < 16; r++) n += (a.regs >> r) & 1;
        if ((a.regs & 1) && !a.vertices.empty() && n) {
            std::memcpy(p, &a.vertices[0], 12);
            have = true;
        } else if (a.regs & 1) {
            const VertexElement& e = a.elements[0];
            const VertexBuffer& b = a.buffers[e.buffer];
            size_t at = size_t(v) * b.stride + e.offset;
            if (b.src && at + 12 <= b.bytes) {
                std::memcpy(p, b.src + at, 12);
                have = true;
            }
        }
        if (have) {
            float o[4];
            for (int i = 0; i < 4; i++)
                o[i] = c.wvp[i * 4] * p[0] + c.wvp[i * 4 + 1] * p[1] + c.wvp[i * 4 + 2] * p[2] + c.wvp[i * 4 + 3] * p[3];
            fprintf(cap_, "\n     pos %g %g %g -> clip %g %g %g %g (z/w %g) vp %u %u %u %u", p[0], p[1], p[2], o[0], o[1],
                    o[2], o[3], o[3] ? o[2] / o[3] : 0.0f, s.viewport.x, s.viewport.y, s.viewport.w, s.viewport.h);
        }
    }
    if (count <= kQuadVertices) {
        CaptureInputs(s, a, c);
    } else {
        // larger draws: the constants, and the first vertex the draw reads, each register's element as its raw bytes
        // (a character drawn nowhere: Rainbow Six 3's teammates, 2026-12-07)
        uint32_t v = 0;
        if (a.index_src && a.index_count)
            v = a.index16 ? static_cast<const uint16_t*>(a.index_src)[0] : static_cast<const uint32_t*>(a.index_src)[0];
        v = uint32_t(int32_t(v) + a.base_vertex);
        fprintf(cap_, "\n     viewport %u %u %u %u z %g %g scissors %u (%u %u %u %u)", s.viewport.x, s.viewport.y,
                s.viewport.w, s.viewport.h, s.viewport.min_z, s.viewport.max_z, s.scissor_count, s.scissors[0],
                s.scissors[1], s.scissors[2], s.scissors[3]);
        fprintf(cap_, "\n     depth zenable %u zscale %g clip %g %g zparams %g %g %g %g fogp %g %g %g %g",
                s.rs[kRsZEnable], s.zscale, Bits(SimpleState(s, kMClipMin)), Bits(SimpleState(s, kMClipMax)),
                c.zparams[0], c.zparams[1], c.zparams[2], c.zparams[3], c.fog[0], c.fog[1], c.fog[2], c.fog[3]);
        fprintf(cap_, "\n     vertex %u (regs %X, base %d)", v, a.regs, a.base_vertex);
        for (int r = 0; r < 16; r++) {
            if (!((a.regs >> r) & 1)) continue;
            const VertexElement& e = a.elements[size_t(r)];
            const VertexBuffer& b = a.buffers[e.buffer];
            fprintf(cap_, " | v%d fmt %u buf %u +%u stride %u:", r, e.format, e.buffer, e.offset, b.stride);
            size_t at = size_t(v) * b.stride + e.offset;
            if (a.vertices.empty() && b.src && at + 16 <= b.bytes) {
                for (int k = 0; k < 16; k++) fprintf(cap_, " %02X", b.src[at + k]);
            }
        }
        for (int r = 0; r < kVsConstants; r++) {
            const auto& cv = s.vsc[r];
            if (cv[0] || cv[1] || cv[2] || cv[3])
                fprintf(cap_, "\n     c%d %g %g %g %g", r - kVsConstantBias, cv[0], cv[1], cv[2], cv[3]);
        }
    }
    fputc('\n', cap_);
}

// each shader once, as translated
void D3D12Backend::CaptureShader(const char* kind, uint64_t key, const std::string& src) {
    if (!cap_sh_.insert(key).second) return;
    char name[48];
    snprintf(name, sizeof(name), "%s_%016llX.hlsl", kind, (unsigned long long)key);
    if (FILE* f = _wfopen((cap_dir_ / name).c_str(), L"w")) {
        fwrite(src.data(), 1, src.size(), f);
        fclose(f);
    }
    fprintf(cap_, "     %s\n", name);
}

void D3D12Backend::CaptureShaders(const State& s, const Assembled& a, const DrawShaders& sh, const PixelKey& pk) {
    std::string src = ReversedDepthHlsl(VertexHlsl(s, a, sh));
    CaptureShader("vs", sh.vkey, sh.quad ? QuadHlsl(std::move(src)) : src);
    CaptureShader("ps", sh.pkey, PixelHlsl(pk));
}

D3D12_SRV_DIMENSION NullViewDimension(uint8_t kind) {
    if (kind == kTexCube) return D3D12_SRV_DIMENSION_TEXTURECUBE;
    if (kind == kTex3D) return D3D12_SRV_DIMENSION_TEXTURE3D;
    return D3D12_SRV_DIMENSION_TEXTURE2D;
}

// A small draw whose every float2 input lies in 0..1: sprites, HUD pieces, text, full screen passes. The console's
// pixel centres sample such a quad from its first texel to half a texel short of its far edge; upscaled, the far
// edge's last half texel is drawn too, and wrapped it blends in the opposite edge (thin dark lines on HUD sprites).
// Clamped, it takes the edge texel instead, which a wrapped texture used once over 0..1 has there anyway.
bool UnitTexcoords(const Assembled& a) {
    constexpr float kLo = -1e-4f;
    constexpr float kHi = 1.0001f;
    constexpr uint32_t kSmallDrawVertices = 4096;  // most vertices a small draw has
    if (!a.vertices.empty() || !a.vertex_count || a.vertex_count > kSmallDrawVertices) return false;
    bool any = false;
    constexpr int kPositionRegister = 0;  // D3DVSDE_POSITION; 2D sprites send x, y in pixels as FLOAT2
    for (int r = kPositionRegister + 1; r < 16; r++) {
        const VertexElement& e = a.elements[size_t(r)];
        if (!(a.regs >> r & 1) || e.format != DXGI_FORMAT_R32G32_FLOAT) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        if (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes) return false;
        for (uint32_t v = 0; v < a.vertex_count; v++) {
            float uv[2];
            std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
            if (!(uv[0] >= kLo && uv[0] <= kHi && uv[1] >= kLo && uv[1] <= kHi)) return false;
        }
        any = true;
    }
    return any;
}

// A small draw whose every float2 input lies within one repeat of the texture, [n, n+1] for a whole n on each axis:
// UnitTexcoords' pictures and their mirror images (Rainbow Six 3's menu panels: each a texture's left half at 0..1 and
// its right half mirrored at 0..-1, 2026-12-17)
bool OnePeriodTexcoords(const Assembled& a) {
    constexpr float kEps = 1e-4f;
    constexpr uint32_t kSmallDrawVertices = 4096;
    constexpr int kTexcoord0 = 9, kTexcoord3 = 12;  // D3DVSDE_TEXCOORD0..3
    if (!a.vertex_count || a.vertex_count > kSmallDrawVertices) return false;
    // the converted path (screen2d's pieces placed on the CPU among them): float4 per register present, in order
    bool converted = !a.vertices.empty();
    uint32_t per = uint32_t(std::popcount(uint32_t(a.regs))) * 4;
    if (converted && a.vertices.size() < size_t(a.vertex_count) * per) return false;
    bool any = false;
    for (int r = 1; r < 16; r++) {
        if (!(a.regs >> r & 1)) continue;
        const VertexElement& e = a.elements[size_t(r)];
        if (converted ? (r < kTexcoord0 || r > kTexcoord3) : e.format != DXGI_FORMAT_R32G32_FLOAT) continue;
        const VertexBuffer& vb = a.buffers[e.buffer];
        uint32_t at = uint32_t(std::popcount(uint32_t(a.regs) & ((1u << r) - 1))) * 4;
        if (!converted && (!vb.src || !vb.stride || uint64_t(a.vertex_count) * vb.stride > vb.bytes)) return false;
        float lo[2] = {1e30f, 1e30f}, hi[2] = {-1e30f, -1e30f};
        for (uint32_t v = 0; v < a.vertex_count; v++) {
            float uv[2];
            if (converted) std::memcpy(uv, &a.vertices[size_t(v) * per + at], sizeof(uv));
            else std::memcpy(uv, vb.src + size_t(v) * vb.stride + e.offset, sizeof(uv));
            for (int k = 0; k < 2; k++) {
                if (!std::isfinite(uv[k])) return false;
                lo[k] = std::min(lo[k], uv[k]);
                hi[k] = std::max(hi[k], uv[k]);
            }
        }
        for (int k = 0; k < 2; k++) {
            float n = std::floor(lo[k] + kEps);
            if (hi[k] > n + 1 + kEps || std::fabs(n) > 64) return false;
        }
        any = true;
    }
    return any;
}

// kTexPicture on the stage of a 2D picture blended by its alpha: a pretransformed draw, a fixed function one with an
// orthographic projection (Rainbow Six 3's menus) or a screen space vertex program's, with source alpha blending and
// the fixed function pixel stages, one stage whose alpha comes from the texture, linear filtered, no mip levels,
// drawn within one repeat of the texture
void MarkPictureStages(const State& s, const Assembled& a, DrawTextures& stages) {
    constexpr uint32_t kBlendSrcAlpha = 0x302, kTaTexture = 2, kTopDisable = 1, kTopSelectArg1 = 2,
                       kTopSelectArg2 = 3;
    if (s.ps || !stages.res[0] || !SimpleState(s, kMBlendEnable) || SimpleState(s, kMSrcBlend) != kBlendSrcAlpha) return;
    const auto& t = s.tss[0];
    if (s.tss[1][kTssColorOp] > kTopDisable || t[kTssMinFilter] != kTexfLinear || t[kTssMagFilter] != kTexfLinear) return;
    uint32_t op = t[kTssAlphaOp], a1 = t[kTssAlphaArg1], a2 = t[kTssAlphaArg2];
    bool reads = op == kTopSelectArg1   ? a1 == kTaTexture
                 : op == kTopSelectArg2 ? a2 == kTaTexture
                                        : op > kTopDisable && (a1 == kTaTexture || a2 == kTaTexture);
    if (!reads) return;
    TexInfo& info = stages.info[0];
    if (info.kind != kTex2D || info.rect || info.shadow || (info.flags & (kTexWide | kTexTarget | kTexFirstSample)) ||
        stages.rt[0] || stages.sv[0].Texture2D.MipLevels != 1)
        return;
    bool program = IsShaderHandle(s.vs_handle) && s.vs && !s.vs->program.empty();
    const auto& proj = s.transforms[kTsProjection];
    bool screen = a.pretransformed || (!program && proj[3] == 0 && proj[7] == 0 && proj[11] == 0 && proj[15] == 1);
    if (!screen && program) {
        static std::unordered_map<uint64_t, bool> known;  // the render thread alone
        auto it = known.find(s.vs->hash);
        screen = it != known.end() ? it->second : (known[s.vs->hash] = ScreenSpaceProgram(s.vs->program));
    }
    if (!screen || !OnePeriodTexcoords(a)) return;
    info.flags |= kTexPicture;
    static bool told = false;
    if (!told) LOGR("d3d12: 2D pictures drawn with picturetap (alpha weighted, within one repeat)");
    told = true;
}

// UnitTexcoords only changes stages that wrap
bool AnyStageWraps(const State& s) {
    for (const auto& t : s.tss) {
        if (t[kTssAddressU] == kTaddressWrap || t[kTssAddressV] == kTaddressWrap) return true;
    }
    return false;
}

// the first slot of the stages' four views, made only when this frame has not made the same set yet
uint32_t D3D12Backend::EnsureViewSet(const DrawTextures& stages) {
    if (view_sets_frame_ != frame_) {
        view_sets_.clear();
        view_sets_frame_ = frame_;
    }
    uint64_t key = Hash(stages.sv, sizeof(stages.sv), Hash(stages.res, sizeof(stages.res)));
    auto it = view_sets_.find(key);
    if (it != view_sets_.end()) return it->second;
    uint32_t slot = AllocSrvSlots(4);
    for (int i = 0; i < 4; i++) {
        dev_->CreateShaderResourceView(stages.res[i], &stages.sv[i], Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    view_sets_[key] = slot;
    return slot;
}

// a stage without a texture gets a null view of its kind; the samplers read the views after
void D3D12Backend::SetTextureViewsAndSamplers(const State& s, const Assembled& a, DrawTextures& stages) {
    for (int i = 0; i < 4; i++) {
        if (stages.res[i]) continue;
        stages.sv[i].ViewDimension = NullViewDimension(stages.info[i].kind);
        stages.sv[i].Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    }
    uint32_t views = EnsureViewSet(stages);
    if (views != binds_.views) cl_->SetGraphicsRootDescriptorTable(2, Gpu(srv_heap_.Get(), views, srv_inc_));
    binds_.views = views;
    bool fixed = !a.pretransformed && !(IsShaderHandle(s.vs_handle) && s.vs && !s.vs->program.empty());
    // Not under a vertex program: its inputs are not its coordinates. Ghost Recon 2's water sends uv in 0..1 and its
    // program tiles the ripple map 15 x 60 times; clamped, one edge row of the map was stretched over the river, a
    // sharp mirror that jumped with each flipbook frame instead of fine ripples (user, 2026-11-19)
    bool program = !a.pretransformed && !fixed;
    // a program's spread picture (UploadConstants) is clamped so its edge texels carry out to the sides
    bool spread = program && g_canvas == screen2d::Canvas::Spread;
    uint32_t samplers = EnsureStageSamplers(s, stages, spread || (!program && AnyStageWraps(s) && UnitTexcoords(a)), fixed);
    if (samplers != binds_.samplers) cl_->SetGraphicsRootDescriptorTable(3, Gpu(smp_heap_.Get(), samplers, smp_inc_));
    binds_.samplers = samplers;
}

// viewport covers the target, the guest viewport is in the shader; scissor clips to it
void D3D12Backend::SetViewportScissor(const State& s, uint32_t gw) {
    float W = float(bound_rt_ ? bound_rt_->w : bound_ds_->w);
    float H = float(bound_rt_ ? bound_rt_->h : bound_ds_->h);
    D3D12_VIEWPORT vp{0, 0, W, H, 0, 1};
    float sc = W / gw;
    LONG x0 = LONG(s.viewport.x * sc);
    LONG y0 = LONG(s.viewport.y * sc);
    LONG x1 = LONG((s.viewport.x + s.viewport.w) * sc);
    LONG y1 = LONG((s.viewport.y + s.viewport.h) * sc);
    if (s.scissor_count) {
        x0 = std::max(x0, LONG(s.scissors[0] * sc));
        y0 = std::max(y0, LONG(s.scissors[1] * sc));
        x1 = std::min(x1, LONG(s.scissors[2] * sc));
        y1 = std::min(y1, LONG(s.scissors[3] * sc));
    }
    // 2D placed for the wide frame (screen2d) moves its clip box with it: a HUD picture drawn in a box of its own
    // (Ghost Recon 2's weapon models) was cut off once narrowed toward the edge
    // only for a draw in a box of its own: a full screen one keeps the whole screen (the scope's picture, wider than
    // the screen, narrowed and still covering it, had its sides cut off)
    bool own_box = s.viewport.x > 0 || s.viewport.w < gw;
    if (own_box && (g_canvas == screen2d::Canvas::Left || g_canvas == screen2d::Canvas::Centre ||
                    g_canvas == screen2d::Canvas::Right)) {
        const float k = app::Narrow(), e = g_canvas == screen2d::Canvas::Centre ? 1.0f : app::HudExtent();
        float anchor = g_canvas == screen2d::Canvas::Left ? -1.0f : g_canvas == screen2d::Canvas::Right ? 1.0f : 0.0f;
        auto narrow = [&](LONG x) {
            float clip = 2.0f * float(x) / W - 1;
            return LONG(std::lround((k * clip + (e - k) * anchor + 1) * 0.5f * W));
        };
        x0 = narrow(x0);
        x1 = narrow(x1);
    }
    D3D12_RECT rect{std::clamp<LONG>(x0, 0, LONG(W)), std::clamp<LONG>(y0, 0, LONG(H)),
                    std::clamp<LONG>(x1, 0, LONG(W)), std::clamp<LONG>(y1, 0, LONG(H))};
    bool same = binds_.rasterizer && !std::memcmp(&vp, &binds_.viewport, sizeof(vp)) &&
                !std::memcmp(&rect, &binds_.scissor, sizeof(rect));
    if (same) return;
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &rect);
    binds_.rasterizer = true;
    binds_.viewport = vp;
    binds_.scissor = rect;
}

void D3D12Backend::SetBlendFactorStencilRef(const State& s) {
    float bf[4];
    Color(SimpleState(s, kMBlendColor), bf);
    uint32_t ref = SimpleState(s, kMStencilRef) & 0xFF;
    if (binds_.output && !std::memcmp(bf, binds_.blend, sizeof(bf)) && ref == binds_.stencil) return;
    cl_->OMSetBlendFactor(bf);
    cl_->OMSetStencilRef(ref);
    binds_.output = true;
    std::memcpy(binds_.blend, bf, sizeof(bf));
    binds_.stencil = ref;
}

D3D_PRIMITIVE_TOPOLOGY PrimitiveTopology(const Assembled& a) {
    if (a.topology == Topology::Points) return D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
    if (a.topology == Topology::Lines) {
        return a.strip ? D3D_PRIMITIVE_TOPOLOGY_LINESTRIP : D3D_PRIMITIVE_TOPOLOGY_LINELIST;
    }
    return a.strip ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
}

void D3D12Backend::UploadVertexBuffers(const Assembled& a) {
    D3D12_VERTEX_BUFFER_VIEW vbv[16];
    for (uint32_t i = 0; i < a.buffer_count; i++) {
        const VertexBuffer& b = a.buffers[i];
        Alloc vb = Upload(b.bytes, 16);
        std::memcpy(vb.cpu, b.src, b.bytes);
        vbv[i] = {vb.gpu, b.bytes, b.stride};
    }
    cl_->IASetVertexBuffers(0, a.buffer_count, vbv);
}

void D3D12Backend::DrawGeometry(const Assembled& a) {
    UploadVertexBuffers(a);
    D3D_PRIMITIVE_TOPOLOGY topology = PrimitiveTopology(a);
    if (topology != binds_.topology) cl_->IASetPrimitiveTopology(topology);
    binds_.topology = topology;
    if (a.index_count) {
        uint32_t ibytes = a.index_count * (a.index16 ? 2 : 4);
        Alloc ib = Upload(ibytes, 4);
        std::memcpy(ib.cpu, a.index_src, ibytes);
        D3D12_INDEX_BUFFER_VIEW ibv{ib.gpu, ibytes, a.index16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT};
        cl_->IASetIndexBuffer(&ibv);
        cl_->DrawIndexedInstanced(a.index_count, 1, 0, a.base_vertex, 0);
    } else {
        cl_->DrawInstanced(a.draw_count, 1, 0, 0);
    }
}

// calls the extension's EndDraw on every return from Draw once made
struct DrawEnd {
    Extension* e;
    ~DrawEnd() {
        if (e) e->EndDraw();
    }
};

// Assemble, timed and counted
bool D3D12Backend::AssembleDraw(const State& s, uint32_t prim, uint32_t start, uint32_t count,
                                const uint8_t* indices, Assembled& a) {
    bool assembled;
    {
        PerfScope perf_assemble{g_perf.assemble};
        assembled = Assemble(s, prim, start, count, indices, a);
    }
    g_perf.verts += a.vertex_count;
    g_perf.raw += a.vertices.empty();
    return assembled;
}

bool D3D12Backend::EnsureQueries() {
    if (query_counts_) return true;
    D3D12_QUERY_HEAP_DESC qd{D3D12_QUERY_HEAP_TYPE_OCCLUSION, kQueries, 0};
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(uint64_t(kQueries) * sizeof(uint64_t));
    void* p = nullptr;
    bool made = SUCCEEDED(dev_->CreateQueryHeap(&qd, IID_PPV_ARGS(&query_heap_))) &&
                SUCCEEDED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                        nullptr, IID_PPV_ARGS(&query_rb_))) &&
                SUCCEEDED(query_rb_->Map(0, nullptr, &p));
    if (!made) {
        LOG_FIRST(1, "d3d12: no occlusion queries, visibility tests stay pending");
        return false;
    }
    query_counts_ = static_cast<const uint64_t*>(p);
    return true;
}

// a draw while the title counts visible pixels gets an occlusion query of its own, kNoQuery otherwise
uint32_t D3D12Backend::BeginCountedDraw(const State& s) {
    if (!s.simple[kMCountEnable >> 2] || !EnsureQueries()) return kNoQuery;
    uint32_t query = query_next_++ % kQueries;
    cl_->BeginQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, query);
    return query;
}

void D3D12Backend::EndCountedDraw(uint32_t query) {
    if (query == kNoQuery) return;
    cl_->EndQuery(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, query);
    uint64_t at = uint64_t(query) * sizeof(uint64_t);
    cl_->ResolveQueryData(query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, query, 1, query_rb_.Get(), at);
    counted_.push_back({query, SamplesPerPixel()});
}

// the console counts its own pixels: the bound target's scale and multisampling come out
float D3D12Backend::SamplesPerPixel() const {
    const Target* t = bound_rt_ ? bound_rt_ : bound_ds_;
    if (!t || !t->gw || !t->gh) return 1;
    float area = float(t->w) * float(t->h) / (float(t->gw) * float(t->gh));
    return area * float(t->res->GetDesc().SampleDesc.Count);
}

// reports whose draws the GPU has finished, written as the console's GPU writes them: time, count, then 0 for done
void D3D12Backend::DeliverReports() {
    constexpr uint32_t kTime = 0;
    constexpr uint32_t kTimeHigh = 4;
    constexpr uint32_t kCount = 8;
    constexpr uint32_t kStatus = 12;
    uint64_t done = fence_->GetCompletedValue();
    while (!reports_.empty() && reports_.front().fence <= done) {
        const Report& r = reports_.front();
        double pixels = 0;
        for (const Query& q : r.queries) pixels += double(query_counts_[q.index]) / q.samples_per_pixel;
        kernel::W32(r.va + kTime, uint32_t(presents_));
        kernel::W32(r.va + kTimeHigh, 0);
        kernel::W32(r.va + kCount, uint32_t(std::lround(pixels)));
        std::atomic_thread_fence(std::memory_order_release);
        kernel::W32(r.va + kStatus, 0);
        reports_.pop_front();
    }
}

constexpr uint32_t kPointList = 1;   // D3DPT_POINTLIST
constexpr uint32_t kTopDisable = 1;  // the XDK's D3DTOP_DISABLE
constexpr int kSpriteStage = 3;

// a program's point sprites under the fixed function stages: the XDK builds their combiners from stage 3 alone,
// the stage with the sprite's coordinates; a pixel shader reads t3 itself. SpriteStageZero disables stage 3.
bool SpriteOnStage3(const State& s, uint32_t prim) {
    bool prog = IsShaderHandle(s.vs_handle) && s.vs && !s.vs->program.empty();
    bool stage3 = s.tss[kSpriteStage][kTssColorOp] != kTopDisable;
    return prim == kPointList && prog && !s.ps && s.rs[kRsPointSpriteEnable] && stage3;
}

// stage 3 drawn as stage 0, the only stage
State SpriteStageZero(const State& s) {
    State moved = s;
    moved.tss[0] = s.tss[kSpriteStage];
    moved.textures[0] = s.textures[kSpriteStage];
    moved.palettes[0] = s.palettes[kSpriteStage];
    for (int i = 1; i < 4; i++) {
        moved.tss[i][kTssColorOp] = kTopDisable;
        moved.tss[i][kTssAlphaOp] = kTopDisable;
        moved.textures[i] = 0;
    }
    return moved;
}

void D3D12Backend::Draw(const State& s, uint32_t prim, uint32_t start, uint32_t count, const uint8_t* indices) {
    if (SpriteOnStage3(s, prim)) {
        Draw(SpriteStageZero(s), prim, start, count, indices);
        return;
    }
    PerfScope perf_draw{g_perf.draw};
    g_perf.draws++;
    if (cap_) CapStep(s.rt);
    uint64_t k0 = 0;  // stage 0's texture key as last latched (GameInfo::canvas_tag tells its pieces apart by it)
    {
        TextureDesc d0;
        if (s.textures[0] && Describe(s.textures[0], d0)) {
            auto it = textures_.find(uint64_t(d0.data));
            if (it != textures_.end()) k0 = it->second.key;
        }
    }
    // the flicker log keys a piece by its first textured stage: Rainbow Six 3's weapon under night vision has its
    // texture in stage 1 only, and keyed by stage 0 (none) it was never tracked (2026-12-14)
    // the stand-ins below too: keyed by stage 0, it had none and vanished while its shaders were made
    uint64_t kf = k0;
    for (int t = 1; t < 4 && !kf; t++) {
        TextureDesc dt;
        if (s.textures[t] && Describe(s.textures[t], dt)) {
            auto it = textures_.find(uint64_t(dt.data));
            if (it != textures_.end()) kf = it->second.key;
        }
    }
    flicker::DrawScope fl{kf, prim, count};  // the flicker log: asked for, and where it stops
    if (DepthCopy(s)) return;
    fl.stage = flicker::kAssembly;
    DrawEnd draw_end{ext_};
    if (ext_) ext_->BeginDraw(s);
    Assembled& a = asm_;
    if (!AssembleDraw(s, prim, start, count, indices, a)) return;
    // a 2D canvas drawn with transforms (the HUD): placed for a 16:9 frame, or hidden
    static bool spreading = false;  // the Spread draw below, already placed
    {
        screen2d::SetDrawTexture(k0);
        g_shift = false;
        if (app::kGame.canvas_shift && k0 && (!s.vs || s.vs->program.empty()) && screen2d::Frame3D()) {
            const auto& p = s.transforms[kTsProjection];
            if (p[3] == 0 && p[7] == 0 && p[11] == 0 && p[15] == 1) {
                float box[4] = {0, 0, 0, 0};
                if (!screen2d::OrthoBox(s, a, box)) std::fill(box, box + 4, 0.0f);
                g_shift = app::kGame.canvas_shift(k0, box, &g_shift_x, &g_shift_y);
            }
        }
    }
    g_canvas = spreading ? screen2d::Canvas::Keep : screen2d::Classify(s, a);
    fl.three_d = g_canvas == screen2d::Canvas::Not;
    fl.stage = flicker::kHidden;
    if (g_canvas == screen2d::Canvas::Hide) return;
    if (fl.three_d && !(s.vs && !s.vs->program.empty())) {
        fl.view = s.transforms[kTsView].data();
        fl.projection = s.transforms[kTsProjection].data();
    }
    fl.stage = flicker::kTargets;
    // Spread (a briefing's map board): drawn over the whole screen with its texture coordinates scaled 4/3 about the
    // middle, through texture 0's transform, so its picture shows 4:3 in the middle and its edge texels carry out to
    // the sides. Only with the texture clamped (else the board would repeat at the sides); the title's state is left
    // as it was (user, 2026-11-18)
    // (a vertex program's spread is done in its epilogue instead: UploadConstants, SetTextureViewsAndSamplers)
    if (g_canvas == screen2d::Canvas::Spread && !(s.vs && !s.vs->program.empty())) {
        constexpr uint32_t kClamp = 3, kCount2 = 2;
        if (s.tss[0][kTssAddressU] != kClamp || s.tss[0][kTssTextureTransformFlags]) {
            LOG_FIRST(4, "2d: briefing board not spread: texture address U %u, transform flags %X", s.tss[0][kTssAddressU],
                      s.tss[0][kTssTextureTransformFlags]);
            g_canvas = screen2d::Canvas::Keep;
        } else {
            static State spread;
            spread = s;
            spread.tss[0][kTssTextureTransformFlags] = kCount2;
            auto& m = spread.transforms[16];  // D3DTS_TEXTURE0, row vectors: u' = u * m[0] + m[8] (2D coordinates)
            m = {};
            const float k = app::Narrow();
            m[0] = 1.0f / k;
            m[5] = m[10] = m[15] = 1.0f;
            m[8] = 0.5f - 0.5f / k;
            LOG_FIRST(2, "2d: briefing board spread to 4:3 in the middle");
            spreading = true;
            Draw(spread, prim, start, count, indices);
            spreading = false;
            return;
        }
    }
    // past the ring every upload is a buffer of its own: seconds lost on a frame that draws a whole level once
    if (CurrentFrame().used > kUploadSize - kUploadReserve) Submit(true);
    if (!BindTargets(s)) return;
    if (ext_ && ext_->Bound(*this, s, bound_rt_, bound_ds_, a.pretransformed) && !BindTargets(s)) return;
    // the target 2D goes to, for a game lining its HUD up with host pixels (the HUD's own, not the last 3D one)
    if (g_canvas != screen2d::Canvas::Not) {
        if (const Target* t = bound_rt_ ? bound_rt_ : bound_ds_) screen2d::SetHostTarget(t->w, t->h, t->samples);
    }

    // vertex shader
    DrawShaders sh = ClassifyShaders(s, a, count);
    if (sh.prog) EnsureProgramHash(s);
    sh.vkey = VertexKey(s, a, sh);
    EnsureVertexShader(s, a, sh);

    // stage textures, then the pixel shader made for them
    DrawTextures stages;
    stage0_key_ = 0;
    // the draw's place first when the game chooses a replacement by it (GameInfo::texture_swap, in BindTexture)
    draw_boxed_ = app::kGame.texture_swap && screen2d::CanvasBox(s, a, draw_box_);
    bool box_tried = app::kGame.texture_swap != nullptr;
    fl.stage = flicker::kTextures;
    if (!BindStageTexturesAndTargets(s, stages)) return;
    fl.stage = flicker::kShaders;
    // where a watched texture is drawn (texturedumper::DrawnBoxes: a game side asks what is on screen where)
    if (texturedumper::DrawBoxWanted(stage0_key_)) {
        if (!box_tried) draw_boxed_ = screen2d::CanvasBox(s, a, draw_box_);
        if (draw_boxed_) texturedumper::AddDrawBox(stage0_key_, {draw_box_[0], draw_box_[1], draw_box_[2], draw_box_[3]});
    }
    MarkPictureStages(s, a, stages);
    PixelKey pk = MakePixelKey(s, stages.info);
    pk.quad = sh.quad;
    sh.pkey = Hash(&pk, sizeof(pk));
    EnsurePixelShader(pk, sh);
    bool shaders = sh.vs_code && sh.ps_code;

    // pipeline
    PsoKey k;
    BuildPipelineKey(s, a, sh.vh, sh.ph, k);
    k.sprite = sh.sprite;
    ID3D12PipelineState* pso = shaders ? EnsurePipeline(k, sh.vs_code, sh.ps_code) : nullptr;
    flicker::g_note_samples = k.samples;  // the F9 draw list
    if (shaders) fl.stage = flicker::kPipeline;
    // its own shaders or pipeline still being made: the general shaders draw it as it is (no wait, nothing left out)
    const char* general_why = nullptr;
    // XBE_GENERAL_ALWAYS=1 draws every draw it can with them (a test that they look the same; XBE_NO_GENERAL=1: none)
    static const bool general_always = [] {
        const char* v = std::getenv("XBE_GENERAL_ALWAYS");
        return v && *v == '1';
    }();
    ID3D12PipelineState* general = pso && !general_always ? nullptr : GeneralPipeline(s, a, sh, pk, general_why);
    if (general) {
        pso = general;
        general_pk_ = &pk;
        flicker::g_note_stood_in = true;
        if (general_draws_++ < 20 || general_draws_ % 1000 == 0)
            LOGR("d3d12: piece %016llX drawn with the general shaders while its own %s made (%llu so far)",
                 (unsigned long long)stage0_key_, shaders ? "pipeline is" : "shaders are",
                 (unsigned long long)general_draws_);
    }
    // stand_ins_: the piece's last pipeline while its new shaders or pipeline are made
    uint64_t piece = 0;
    if (uint64_t tex = stage0_key_ ? stage0_key_ : kf) {  // the first textured stage (kf above)
        uint64_t p[3] = {tex, prim, Hash(k.elements, sizeof(k.elements))};
        piece = Hash(p, sizeof(p));
    }
    if (general) {
    } else if (pso && piece) {
        stand_ins_[piece] = {k, pso, frame_, sh.prog, sh.quad, sh.fixed_transform, sh.sprite};
    } else if (!pso && piece) {
        auto it = stand_ins_.find(piece);
        // why none fits, first failing check (DIAGNOSTIC 2026-12-14: the weapon still went at night vision's first use)
        const char* why = nullptr;
        if (it == stand_ins_.end()) {
            why = "never drawn";
        } else {
            const StandIn& in = it->second;
            const PsoKey& o = in.k;
            if (frame_ - in.frame > kStandInFrames) why = "not drawn lately";
            else if (in.prog != sh.prog || in.quad != sh.quad || in.fixed_transform != sh.fixed_transform ||
                     in.sprite != sh.sprite)
                why = "another kind of shader";
            else if (o.regs != k.regs || o.topo != k.topo ||
                     std::memcmp(o.elements, k.elements, sizeof(k.elements)) != 0)
                why = "another vertex layout";
            else if (o.has_rt != k.has_rt || o.has_ds != k.has_ds || o.rtfmt != k.rtfmt)
                why = "another target";
            else if (o.samples != k.samples)
                why = "another MSAA sample count";
            // it must blend, test depth and stencil as the draw does: another blend shows the piece as something
            // else (a shadow drawn without its blend darkens a whole area; user's run, 2026-12-14)
            else if (o.blend != k.blend || o.src != k.src || o.dst != k.dst || o.op != k.op || o.wmask != k.wmask)
                why = "another blend";
            else if (o.zen != k.zen || o.zwrite != k.zwrite || o.zfunc != k.zfunc || o.sten != k.sten ||
                     o.sfunc != k.sfunc || o.smask != k.smask || o.swmask != k.swmask || o.sfail != k.sfail ||
                     o.szfail != k.szfail || o.spass != k.spass)
                why = "another depth or stencil test";
            if (!why) {
                pso = in.pso;
                flicker::g_note_stood_in = true;
                if (stand_in_draws_++ < 12 || stand_in_draws_ % 500 == 0)
                    LOGR("d3d12: piece %016llX drawn with its last pipeline while its new %s made (frame %llu, "
                         "%llu so far)",
                         (unsigned long long)stage0_key_, shaders ? "pipeline is" : "shaders are",
                         (unsigned long long)frame_, (unsigned long long)stand_in_draws_);
            }
        }
        // at most 6 lines a second of each kind (a fixed total ran out before the user's night vision moments)
        bool is_new = why && std::strcmp(why, "never drawn") == 0;
        static int64_t second[2] = {-1, -1};
        static int in_second[2] = {};
        int64_t now_s = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::steady_clock::now().time_since_epoch())
                            .count();
        int kind = is_new ? 1 : 0;
        if (second[kind] != now_s) second[kind] = now_s, in_second[kind] = 0;
        if (why && in_second[kind]++ < 6)
            LOGR("d3d12: piece %016llX (%u vertices, %u samples) left out (new %s being made), no stand-in: %s, no general shaders: %s "
                 "(frame %llu)",
                 (unsigned long long)stage0_key_, count, k.samples, shaders ? "pipeline" : "shaders", why, general_why ? general_why : "?",
                 (unsigned long long)frame_);
        // A piece on screen lately that no stand-in fits (a new pass over it: another blend; night vision's target
        // without MSAA) waits for its shaders and pipeline, at most kStandInWait (user's choice, 2026-12-14: a brief
        // first-play hitch over the building's lighting and the weapon flicking). Things never drawn, or not lately
        // (loads, a new room), still come a frame or two late: waiting for all of them was a stutter (2026-12-13)
        if (why && !is_new && std::strcmp(why, "not drawn lately") != 0) {
            auto start = std::chrono::steady_clock::now(), until = start + kStandInWait;
            auto wait = [&](std::unordered_set<uint64_t>& pending, auto& done, uint64_t h) {
                for (;;) {
                    {
                        std::lock_guard l(async_lock_);
                        if (done.count(h) || !pending.count(h)) return;
                    }
                    if (std::chrono::steady_clock::now() >= until) return;
                    std::this_thread::yield();
                }
            };
            if (!sh.vs_code) {
                wait(shader_pending_, shader_done_, sh.vh);
                sh.vs_code = TakeShader(sh.vh);
            }
            if (!sh.ps_code) {
                wait(shader_pending_, shader_done_, sh.ph);
                sh.ps_code = TakeShader(sh.ph);
            }
            if (sh.vs_code && sh.ps_code) {
                pso = EnsurePipeline(k, sh.vs_code, sh.ps_code);
                if (!pso) {
                    wait(pso_pending_, pso_done_, Hash(&k, sizeof(k)));
                    pso = EnsurePipeline(k, sh.vs_code, sh.ps_code);
                }
            }
            double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            static int waits = 0;
            if (waits++ < 60)
                LOGR("d3d12: piece %016llX waited %.1f ms for its %s (%s): %s", (unsigned long long)stage0_key_, ms,
                     shaders ? "pipeline" : "shaders and pipeline", why, pso ? "drawn" : "still not made, left out");
        }
    }
    // A draw into a picture of the game's own (not a frame presented) may be drawn once and kept: Rainbow Six 3's
    // flashbang draws its white flash into a 256x256 target once, at the bang, and fades that over the screen for
    // seconds. Left out while its shaders or pipeline were made, the picture stayed black and the flash only darkened
    // (user, 2026-12-16). Such a draw waits for them (a brief hitch the first time; then they are in the cache)
    if (!pso && !general && s.rt.data && !presented_.count(s.rt.data & 0x0FFFFFFF)) {
        auto start = std::chrono::steady_clock::now(), until = start + std::chrono::seconds(2);
        auto wait = [&](std::unordered_set<uint64_t>& pending, auto& done, uint64_t h) {
            for (;;) {
                {
                    std::lock_guard l(async_lock_);
                    if (done.count(h) || !pending.count(h)) return;
                }
                if (std::chrono::steady_clock::now() >= until) return;
                std::this_thread::yield();
            }
        };
        if (!sh.vs_code) {
            wait(shader_pending_, shader_done_, sh.vh);
            sh.vs_code = TakeShader(sh.vh);
        }
        if (!sh.ps_code) {
            wait(shader_pending_, shader_done_, sh.ph);
            sh.ps_code = TakeShader(sh.ph);
        }
        if (sh.vs_code && sh.ps_code) {
            pso = EnsurePipeline(k, sh.vs_code, sh.ps_code);
            if (!pso) {
                wait(pso_pending_, pso_done_, Hash(&k, sizeof(k)));
                pso = EnsurePipeline(k, sh.vs_code, sh.ps_code);
            }
        }
        double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        static int waits = 0;
        if (waits++ < 40)
            LOGR("d3d12: a draw into picture %08X waited %.1f ms for its %s: %s", s.rt.data, ms,
                 shaders ? "pipeline" : "shaders and pipeline", pso ? "drawn" : "still not made, left out");
    }
    if (!pso) return;
    fl.stage = flicker::kDrawn;
    if (ext_) binds_ = {};  // the extension may set anything
    if (pso != binds_.pso) cl_->SetPipelineState(pso);
    binds_.pso = pso;

    // constants
    GuestExtent size;
    SurfaceSize(bound_rt_ ? s.rt : s.zs, size.w, size.h);
    DrawConstants c{};
    UploadConstants(s, sh, k, stages, size, c);
    general_pk_ = nullptr;
    if (ext_) binds_ = {};

    if (cap_) {
        CaptureDraw(s, prim, count, k, c, stages);
        EndDrawCapture(s, a, count, c);
        CaptureShaders(s, a, sh, pk);
    }

    // texture views and samplers, viewport and scissor, blend factor and stencil reference
    SetTextureViewsAndSamplers(s, a, stages);
    SetViewportScissor(s, size.w);
    SetBlendFactorStencilRef(s);

    // geometry, counted while the title runs a visibility test
    uint32_t query = BeginCountedDraw(s);
    {
        uint32_t centre = 0;
        if (bound_rt_ && bound_rt_->samples > 1 && !presented_.empty() && !presented_.count(bound_rt_->data & 0x0FFFFFFF)) {
            centre = bound_rt_->samples;
            static std::unordered_set<uint32_t> told;
            if (told.size() < 16 && told.insert(bound_rt_->data).second)
                LOGR("d3d12: off screen MSAA target %08X (%ux%u): samples at pixel centres", bound_rt_->data,
                     bound_rt_->gw, bound_rt_->gh);
        }
        // a layer laid over the whole screen (Spread) has no edge to smooth but the join of its two triangles: under
        // MSAA the pixels along it took both triangles' (centroid) texture reads, and Ghost Recon 2's scope ring mask
        // showed a dotted diagonal line in its upper left (F8; user, 2026-11-27): one sample place, one triangle
        if (bound_rt_ && bound_rt_->samples > 1 && g_canvas == screen2d::Canvas::Spread) centre = bound_rt_->samples;
        CentreSamples(centre);
    }
    DrawGeometry(a);
    EndCountedDraw(query);
    // F3: the target after each large draw with a pixel program, to see what it left (Rainbow Six 3's teammates)
    if (cap_ && s.ps && count > 1000 && bound_rt_) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_after_%08X", cap_i_ - 1, bound_rt_->data);
        CapSave(*bound_rt_, name);
        if (bound_ds_) {
            snprintf(name, sizeof(name), "%04u_after_%08X_z", cap_i_ - 1, bound_ds_->data);
            CapSave(*bound_ds_, name);
        }
    }
}

// a guest rect scaled to the target and clamped to it
D3D12_RECT ScaledRect(const Target& t, int x0, int y0, int x1, int y1) {
    float sc = float(t.w) / t.gw;
    return {std::clamp<LONG>(LONG(x0 * sc), 0, t.w), std::clamp<LONG>(LONG(y0 * sc), 0, t.h),
            std::clamp<LONG>(LONG(x1 * sc), 0, t.w), std::clamp<LONG>(LONG(y1 * sc), 0, t.h)};
}

// rs: the rects buffer, reused across targets
void D3D12Backend::ClearTarget(Target& t, const State& s, const ClearArgs& c, std::vector<D3D12_RECT>& rs) {
    rs.clear();
    if (c.count && c.rects) {
        for (uint32_t i = 0; i < c.count; i++) {
            int32_t r[4];
            std::memcpy(r, c.rects + size_t(i) * sizeof(r), sizeof(r));
            rs.push_back(ScaledRect(t, r[0], r[1], r[2], r[3]));
        }
    } else {
        const auto& v = s.viewport;
        rs.push_back(ScaledRect(t, int(v.x), int(v.y), int(v.x + v.w), int(v.y + v.h)));
    }
    if (t.depth) {
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        D3D12_CLEAR_FLAGS cf = D3D12_CLEAR_FLAGS(((c.flags & kClearZ) ? D3D12_CLEAR_FLAG_DEPTH : 0) |
                                                 ((c.flags & kClearStencil) ? D3D12_CLEAR_FLAG_STENCIL : 0));
        float reversed = 1 - std::clamp(c.z, 0.0f, 1.0f);
        cl_->ClearDepthStencilView(Cpu(dsv_heap_.Get(), t.view, dsv_inc_), cf, reversed, UINT8(c.stencil),
                                   UINT(rs.size()), rs.data());
    } else {
        // pixels the CPU wrote before this clear go in first, a later upload would paint over the clear
        if (LatchCpuWrite(t) || t.cpu) UploadTarget(t, s.rt);
        Transition(t.res.Get(), t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
        float col[4];
        Color(c.color, col);
        for (int i = 0; t.range != 1 && i < 3; i++) col[i] /= t.range;
        // D3DCLEAR_TARGET_R/G/B/A are bits 4 to 7, D3D12's write mask has the same order
        uint8_t mask = uint8_t((c.flags & kClearTarget) >> 4);
        if (mask == D3D12_COLOR_WRITE_ENABLE_ALL) {
            cl_->ClearRenderTargetView(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), col, UINT(rs.size()), rs.data());
        } else {
            ClearChannels(t, col, mask, rs);
        }
    }
    t.drawn = true;
    t.one_fresh = false;
    t.writes++;
    t.cpu = false;
}

// ClearChannels' pipeline for the target format and channel mask, kept in blit_psos_; null when it can't be made
ID3D12PipelineState* D3D12Backend::EnsureClearPipeline(DXGI_FORMAT rtv, uint8_t mask, uint32_t samples) {
    uint64_t seed = uint64_t(rtv) << 8 | mask | uint64_t(samples) << 40;
    auto& pso = blit_psos_[Hash(kClearHlsl, std::strlen(kClearHlsl), seed)];
    if (pso) return pso.Get();
    uint64_t h;
    ID3DBlob* vs = Compile(kClearHlsl, "vs", "vs_5_0", h);
    ID3DBlob* ps = Compile(kClearHlsl, "psmain", "ps_5_0", h);
    if (!vs || !ps) return nullptr;
    D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, rtv, samples);
    d.BlendState.RenderTarget[0].RenderTargetWriteMask = mask;
    if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return nullptr;
    return pso.Get();
}

// a clear of some colour channels: drawn over each rect writing only those
void D3D12Backend::ClearChannels(Target& t, const float col[4], uint8_t mask, const std::vector<D3D12_RECT>& rs) {
    ID3D12PipelineState* pso = EnsureClearPipeline(t.fmt, mask, t.samples);
    if (!pso) {
        LOG_FIRST(4, "d3d12: channel clear pipeline failed, mask %X", mask);
        return;
    }
    SetBlitTarget(Cpu(rtv_heap_.Get(), t.view, rtv_inc_), t.w, t.h);
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, col, 4 * sizeof(float));
    uint32_t slot = AllocSrvSlots(1);
    for (const D3D12_RECT& r : rs) {
        cl_->RSSetScissorRects(1, &r);
        binds_ = {};
        DrawFullScreen(pso, cb.gpu, slot);
    }
}

void D3D12Backend::Clear(const State& s, uint32_t count, const uint8_t* rects, uint32_t flags, uint32_t color, float z,
                         uint32_t stencil) {
    PerfScope perf_clear{g_perf.clear};
    if (cap_) {
        CapStep(s.rt);
        fprintf(cap_, "%04u clear rt %08X ds %08X flags %X color %08X z %.3f\n", cap_i_++, s.rt.data, s.zs.data, flags,
                color, z);
    }
    Target* rt = (flags & kClearTarget) ? EnsureTarget(s.rt, false) : nullptr;
    Target* ds = (flags & (kClearZ | kClearStencil)) ? EnsureTarget(s.zs, true) : nullptr;
    uint32_t gw;
    uint32_t gh;
    SurfaceSize(rt ? s.rt : s.zs, gw, gh);
    std::vector<D3D12_RECT> rs;
    ClearArgs c{.count = count, .rects = rects, .flags = flags, .color = color, .z = z, .stencil = stencil};
    for (Target* t : {rt, ds}) {
        if (t) ClearTarget(*t, s, c, rs);
    }
}

// CopyRects' guest lists: src_rects RECTs, dst_points POINTs, all int32
constexpr uint32_t kGuestRectBytes = 16;
constexpr uint32_t kRectLeft = 0;
constexpr uint32_t kRectTop = 4;
constexpr uint32_t kRectRight = 8;
constexpr uint32_t kRectBottom = 12;
constexpr uint32_t kGuestPointBytes = 8;
constexpr uint32_t kPointX = 0;
constexpr uint32_t kPointY = 4;

struct GuestRect {
    int32_t left;
    int32_t top;
    int32_t right;
    int32_t bottom;
};

struct GuestPoint {
    int32_t x;
    int32_t y;
};

GuestRect ReadGuestRect(uint32_t rects, uint32_t i) {
    uint32_t r = rects + i * kGuestRectBytes;
    GuestRect g;
    g.left = int32_t(kernel::R32(r + kRectLeft));
    g.top = int32_t(kernel::R32(r + kRectTop));
    g.right = int32_t(kernel::R32(r + kRectRight));
    g.bottom = int32_t(kernel::R32(r + kRectBottom));
    return g;
}

GuestPoint ReadGuestPoint(uint32_t points, uint32_t i) {
    uint32_t p = points + i * kGuestPointBytes;
    GuestPoint g;
    g.x = int32_t(kernel::R32(p + kPointX));
    g.y = int32_t(kernel::R32(p + kPointY));
    return g;
}

// a drawn copy's rect in guest pixels: the source corners and where it lands
struct DrawnRect {
    float x0 = 0;
    float y0 = 0;
    float x1 = 0;
    float y1 = 0;
    float dx = 0;
    float dy = 0;
};

// without dst_points the rect lands where it is
DrawnRect ReadDrawnRect(uint32_t src_rects, uint32_t dst_points, uint32_t i) {
    GuestRect g = ReadGuestRect(src_rects, i);
    DrawnRect r;
    r.x0 = float(g.left);
    r.y0 = float(g.top);
    r.x1 = float(g.right);
    r.y1 = float(g.bottom);
    r.dx = r.x0;
    r.dy = r.y0;
    if (dst_points) {
        GuestPoint p = ReadGuestPoint(dst_points, i);
        r.dx = float(p.x);
        r.dy = float(p.y);
    }
    return r;
}

// a guest coordinate read as unsigned, times the host scale
UINT ScaleUnsigned(int32_t v, float sc) { return UINT(uint32_t(v) * sc); }

// a drawn copy's taps round down a ratio a hair over a whole number
constexpr float kTapsSlack = 1e-3f;

// one Blit per rect: for formats that differ
void D3D12Backend::CopyByDraw(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state,
                              Target& dst_t, const CopyList& l) {
    Transition(src_res, src_state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(dst_t.res.Get(), dst_t.state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), dst_t.view, rtv_inc_);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    float gw = src_t.gw * l.kx, gh = src_t.gh * l.ky;  // the source in the guest pixels the rects use
    float src_scale = float(src_t.w) / gw;
    float dst_scale = float(dst_t.w) / dst_t.gw;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    for (uint32_t i = 0; i < n; i++) {
        float whole_w = std::min(gw, float(dst_t.gw));
        float whole_h = std::min(gh, float(dst_t.gh));
        DrawnRect r{.x0 = 0, .y0 = 0, .x1 = whole_w, .y1 = whole_h};
        if (listed) r = ReadDrawnRect(l.src_rects, l.dst_points, i);
        if (r.x1 <= r.x0 || r.y1 <= r.y0) continue;
        D3D12_VIEWPORT vp{r.dx * dst_scale, r.dy * dst_scale, (r.x1 - r.x0) * dst_scale, (r.y1 - r.y0) * dst_scale,
                          0, 1};
        LONG right = std::min(LONG(vp.TopLeftX + vp.Width), LONG(dst_t.w));
        LONG bottom = std::min(LONG(vp.TopLeftY + vp.Height), LONG(dst_t.h));
        D3D12_RECT scissor{LONG(vp.TopLeftX), LONG(vp.TopLeftY), right, bottom};
        if (scissor.right <= scissor.left || scissor.bottom <= scissor.top) continue;
        cl_->RSSetViewports(1, &vp);
        cl_->RSSetScissorRects(1, &scissor);
        binds_ = {};
        float uv[4] = {r.x0 / gw, r.y0 / gh, (r.x1 - r.x0) / gw, (r.y1 - r.y0) / gh};
        uint32_t taps = uint32_t(std::ceil(std::max(src_scale / dst_scale, 1.0f) - kTapsSlack));
        float mul = 1 / dst_t.range;
        BlitOptions o{.alpha = true, .taps = taps, .mul = mul, .rtv = dst_t.fmt, .samples = dst_t.samples};
        Blit(src_res, src_t.fmt, uv, o);
    }
    dst_t.drawn = true;
    dst_t.one_fresh = false;
    dst_t.writes++;
    bound_rt_ = bound_ds_ = nullptr;
}

// one CopyTextureRegion per rect, clamped to both targets
void D3D12Backend::CopyByRegion(const Target& src_t, ID3D12Resource* src_res, D3D12_RESOURCE_STATES& src_state,
                                Target& dst_t, const CopyList& l) {
    Transition(src_res, src_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Transition(dst_t.res.Get(), dst_t.state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dl{dst_t.res.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{src_res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    float dst_scale = float(dst_t.w) / dst_t.gw;
    bool listed = l.count && l.src_rects;
    uint32_t n = listed ? l.count : 1;
    for (uint32_t i = 0; i < n; i++) {
        D3D12_BOX b{0, 0, 0, std::min(src_t.w, dst_t.w), std::min(src_t.h, dst_t.h), 1};
        uint32_t dx = 0;
        uint32_t dy = 0;
        if (listed) {
            GuestRect r = ReadGuestRect(l.src_rects, i);
            b.left = ScaleUnsigned(r.left, dst_scale);
            b.top = ScaleUnsigned(r.top, dst_scale);
            b.right = std::min(ScaleUnsigned(r.right, dst_scale), src_t.w);
            b.bottom = std::min(ScaleUnsigned(r.bottom, dst_scale), src_t.h);
            dx = b.left;
            dy = b.top;
            if (l.dst_points) {
                GuestPoint p = ReadGuestPoint(l.dst_points, i);
                dx = ScaleUnsigned(p.x, dst_scale);
                dy = ScaleUnsigned(p.y, dst_scale);
            }
        }
        if (b.right <= b.left || b.bottom <= b.top || dx >= dst_t.w || dy >= dst_t.h) continue;
        b.right = std::min<UINT>(b.right, b.left + dst_t.w - dx);
        b.bottom = std::min<UINT>(b.bottom, b.top + dst_t.h - dy);
        cl_->CopyTextureRegion(&dl, dx, dy, 0, &sl, &b);
    }
    dst_t.drawn = true;
    dst_t.one_fresh = false;
    dst_t.writes++;
    bound_rt_ = bound_ds_ = nullptr;
}

void D3D12Backend::Copy(const Surface& src, const Surface& dst, uint32_t count, uint32_t src_rects,
                        uint32_t dst_points, float src_kx, float src_ky) {
    PerfScope perf_copy{g_perf.copy};
    Target* src_t = FindTarget(src, false);
    if (cap_) {
        const char* from = "memory";
        if (src_t) from = src_t->drawn ? "target" : "idle target";
        fprintf(cap_, "%04u copy %08X %s to %08X\n", cap_i_++, src.data, from, dst.data);
    }
    // pixels the CPU made: the copy happens in memory, textures and targets pick it up from there
    if (!src_t || !src_t->drawn) {
        if (!CopySurfaceMemory(src, dst, count, src_rects, dst_points)) {
            LOG_FIRST(8, "d3d12: CopyRects %08X to %08X skipped", src.data, dst.data);
        } else if (Target* dst_t = FindTarget(dst, false)) {
            UploadTarget(*dst_t, dst);
        }
        return;
    }
    Resolve(*src_t);
    Target* dst_t = EnsureTarget(dst, false);
    if (!dst_t || src_t == dst_t) return;
    CopyList l{.count = count, .src_rects = src_rects, .dst_points = dst_points, .kx = src_kx, .ky = src_ky};
    // a multisampled source is read from its one sample copy
    ID3D12Resource* src_res = src_t->res.Get();
    D3D12_RESOURCE_STATES* src_state = &src_t->state;
    if (src_t->samples > 1) {
        src_res = Single(*src_t, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (!src_res) return;
        src_state = &src_t->one_state;
    }
    if (src_t->fmt != dst_t->fmt || src_kx != 1 || src_ky != 1 || dst_t->samples > 1) {
        // formats or scales differ, or a multisampled target's samples have to be written: drawn across
        CopyByDraw(*src_t, src_res, *src_state, *dst_t, l);
        return;
    }
    CopyByRegion(*src_t, src_res, *src_state, *dst_t, l);
    if (cap_) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_copy_%08X", cap_i_, dst_t->data);
        CapSave(*dst_t, name);
    }
}

void D3D12Backend::ResizeSwap() {
    HWND hwnd = static_cast<HWND>(app::Window());
    RECT rc;
    GetClientRect(hwnd, &rc);
    uint32_t w = std::max<LONG>(rc.right - rc.left, 1);
    uint32_t h = std::max<LONG>(rc.bottom - rc.top, 1);
    bool hdr = hdr_display_ && app::Get().hdr_output;
    if (w == bb_w_ && h == bb_h_ && hdr == hdr_want_) return;
    Flush();
    for (auto& f : frames_) {
        if (f.fence) WaitFence(f.fence);
    }
    for (auto& b : bb_) b.Reset();
    hdr_want_ = hdr;
    hdr_out_ = hdr && ResizeBackBuffers(w, h, kHdr10Format, DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020);
    if (!hdr_out_) ResizeBackBuffers(w, h, kBgra, DXGI_COLOR_SPACE_RGB_FULL_G22_NONE_P709);
    if (hdr && !hdr_out_) LOGR("Display HDR: the swap chain can't show HDR10, SDR it is");
    else if (hdr_out_) LOGR("Display HDR: HDR10 output, SDR white %.0f nits, peak %.0f nits", paper_nits_, peak_nits_);
    CreateBackBufferViews();
    bb_w_ = w;
    bb_h_ = h;
}

// false when the swap chain can't present in that colour space
bool D3D12Backend::ResizeBackBuffers(uint32_t w, uint32_t h, DXGI_FORMAT fmt, DXGI_COLOR_SPACE_TYPE space) {
    UINT flags = tearing_ ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    if (FAILED(swap_->ResizeBuffers(kFrames, w, h, fmt, flags))) return false;
    UINT support = 0;
    swap_->CheckColorSpaceSupport(space, &support);
    if (!(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) return false;
    return SUCCEEDED(swap_->SetColorSpace1(space));
}

// the window's display: whether Windows HDR is on there, its peak and SDR white; a factory made before Windows HDR
// was switched no longer tells, so a new one is made then
void D3D12Backend::UpdateHdrDisplay() {
    HMONITOR mon = MonitorFromWindow(static_cast<HWND>(app::Window()), MONITOR_DEFAULTTONEAREST);
    if (mon == hdr_mon_ && factory_->IsCurrent()) return;
    hdr_mon_ = mon;
    ComPtr<IDXGIFactory4> fresh;
    if (!factory_->IsCurrent() && SUCCEEDED(CreateDXGIFactory2(0, IID_PPV_ARGS(&fresh)))) factory_ = fresh;
    DXGI_OUTPUT_DESC1 desc{};
    bool found = FindOutput(factory_.Get(), mon, desc);
    hdr_display_ = found && desc.ColorSpace == DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020;
    bool known_peak = found && desc.MaxLuminance > 0 && desc.MaxLuminance <= kMaxPeakNits;
    peak_nits_ = known_peak ? desc.MaxLuminance : kDefaultPeakNits;
    paper_nits_ = SdrWhiteNits(mon);
    app::SetHdrDisplay(hdr_display_);
    LOGR("Display HDR: %s, peak %.0f nits, SDR white %.0f nits", hdr_display_ ? "on" : "off", peak_nits_,
         paper_nits_);
}

bool D3D12Backend::EnsureOutTargets() {
    if (out_[kOutFrame] && out_[kOutPanel] && out_w_ == bb_w_ && out_h_ == bb_h_) return true;
    out_w_ = out_h_ = 0;
    const DXGI_FORMAT formats[kOutTargets] = {kOutFrameFormat, kBgra};
    for (int i = 0; i < kOutTargets; i++) {
        if (out_[i]) CurrentFrame().garbage.push_back(out_[i]);
        out_[i].Reset();
        if (out_rtv_[i] == UINT32_MAX) {
            if (free_rtv_.empty()) return false;
            out_rtv_[i] = free_rtv_.back();
            free_rtv_.pop_back();
        }
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(formats[i], bb_w_, bb_h_);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        out_state_[i] = D3D12_RESOURCE_STATE_RENDER_TARGET;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, out_state_[i], nullptr,
                                                 IID_PPV_ARGS(&out_[i])))) {
            LOGE("d3d12: no %ux%u HDR10 output target", bb_w_, bb_h_);
            out_[0].Reset();
            out_[1].Reset();
            return false;
        }
        dev_->CreateRenderTargetView(out_[i].Get(), nullptr, Cpu(rtv_heap_.Get(), out_rtv_[i], rtv_inc_));
    }
    out_w_ = bb_w_;
    out_h_ = bb_h_;
    return true;
}

// the frame and the overlay into their own targets, then both into the back buffer as HDR10, the overlay at SDR white
void D3D12Backend::DrawHdrFrame(Target* t, ID3D12Resource* shown, D3D12_CPU_DESCRIPTOR_HANDLE bb) {
    D3D12_CPU_DESCRIPTOR_HANDLE frame = Cpu(rtv_heap_.Get(), out_rtv_[kOutFrame], rtv_inc_);
    D3D12_CPU_DESCRIPTOR_HANDLE panel = Cpu(rtv_heap_.Get(), out_rtv_[kOutPanel], rtv_inc_);
    float clear[4] = {0, 0, 0, 0};
    for (int i = 0; i < kOutTargets; i++)
        Transition(out_[i].Get(), out_state_[i], D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->ClearRenderTargetView(frame, clear, 0, nullptr);
    cl_->ClearRenderTargetView(panel, clear, 0, nullptr);
    cl_->OMSetRenderTargets(1, &frame, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    if (t && shown) BlitFrame(*t, shown, kOutFrameFormat);
    cl_->OMSetRenderTargets(1, &panel, FALSE, nullptr);
    RenderUi();
    Begin();  // RenderUi left ImGui's heap and root signature bound
    for (int i = 0; i < kOutTargets; i++)
        Transition(out_[i].Get(), out_state_[i], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    ID3D12Resource* const src[3] = {out_[kOutFrame].Get(), out_[kOutPanel].Get(), nullptr};
    const DXGI_FORMAT fmt[3] = {kOutFrameFormat, kBgra, kBgra};
    float p[8] = {paper_nits_, peak_nits_, 0, 0, 0, 0, 0, 0};
    Pass(kHdrHlsl, "hdr10", kHdr10Format, bb, bb_w_, bb_h_, src, fmt, p, -1);
}

void D3D12Backend::FinishCapture(const Surface& front) {
    CapStep(Surface{});
    if (Target* f = FindTarget(front, false)) {
        CapSave(*f, "final");
        CapSave(*f, "final_host", true);  // DIAGNOSTIC (2026-12-14): at host size, for pixel exact HUD checks
    }
    for (auto& t : cap_tex_) {
        char name[32];
        snprintf(name, sizeof(name), "tex_%08X", t.data);
        D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        CapSave({.res = t.res.Get(), .state = &st, .fmt = t.fmt, .w = t.w, .h = t.h}, name);
    }
    fclose(cap_);
    cap_ = nullptr;
    cap_tex_.clear();
    LOGI("d3d12: frame captured to %s", cap_dir_.string().c_str());
}

void D3D12Backend::StartCapture() {
    char frame[16];
    snprintf(frame, sizeof(frame), "%02d", cap_n_++);
    std::error_code ec;
    cap_dir_ = std::filesystem::weakly_canonical(app::ExeDir() / diag::CaptureDir() / cap_stamp_ / frame, ec);
    std::filesystem::create_directories(cap_dir_, ec);
    cap_ = _wfopen((cap_dir_ / "frame.txt").c_str(), L"w");
    cap_i_ = cap_rt_ = 0;
    cap_seen_.clear();
    cap_sh_.clear();
}

// ramp_ holds the red, green and blue ramps, 256 entries each
constexpr int kRampRed = 0;
constexpr int kRampGreen = 256;
constexpr int kRampBlue = 512;

void D3D12Backend::UploadGammaRamp() {
    constexpr uint32_t kRampBytes = 256 * 4;  // one BGRA texel per ramp entry
    ramp_dirty_ = false;
    Alloc a = Upload(kRampBytes + D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    bool identity = true;
    for (int i = 0; i < 256; i++) {
        uint8_t* p = a.cpu + i * 4;
        p[0] = ramp_[kRampBlue + i];
        p[1] = ramp_[kRampGreen + i];
        p[2] = ramp_[kRampRed + i];
        p[3] = 255;
        identity &= ramp_[kRampRed + i] == i && ramp_[kRampGreen + i] == i && ramp_[kRampBlue + i] == i;
    }
    gamma_ = !identity;
    Transition(lut_.Get(), lut_state_, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dl{lut_.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    sl.PlacedFootprint.Offset = a.off;
    sl.PlacedFootprint.Footprint = {DXGI_FORMAT_B8G8R8A8_UNORM, 256, 1, 1, kRampBytes};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
}

// SMAA (smaa_shader.h, the reference shader) before kSmaaHlsl: constants at b1 as Pass binds them, its samplers as
// the blit samplers (linear at s0, point at s1)
const char* kSmaaConfig = R"(
cbuffer P : register(b1) { float4 metrics; float4 unused; };
#define SMAA_RT_METRICS metrics
#define SMAA_CUSTOM_SL
#define SMAA_THRESHOLD 0.05
#define SMAA_MAX_SEARCH_STEPS 16
#define SMAA_MAX_SEARCH_STEPS_DIAG 8
#define SMAA_CORNER_ROUNDING 25
SamplerState LinearSampler : register(s0);
SamplerState PointSampler : register(s1);
#define SMAATexture2D(tex) Texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) tex.SampleLevel(LinearSampler, coord, 0)
#define SMAASampleLevelZeroPoint(tex, coord) tex.SampleLevel(PointSampler, coord, 0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) tex.SampleLevel(LinearSampler, coord, 0, offset)
#define SMAASample(tex, coord) tex.Sample(LinearSampler, coord)
#define SMAASamplePoint(tex, coord) tex.Sample(PointSampler, coord)
#define SMAASampleOffset(tex, coord, offset) tex.Sample(LinearSampler, coord, offset)
#define SMAAGather(tex, coord) tex.Gather(LinearSampler, coord, 0)
#define SMAA_FLATTEN [flatten]
#define SMAA_BRANCH [branch]
)";

// after kSmaaHlsl: edges from the frame's luma, blend weights from edges, area and search, then the frame blended
const char* kSmaaPasses = R"(
Texture2D tex0 : register(t0);
Texture2D tex1 : register(t1);
Texture2D tex2 : register(t2);
struct SmaaEdgeV { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 o[3] : TEXCOORD1; };
struct SmaaWeightV { float4 p : SV_Position; float2 uv : TEXCOORD0; float2 pix : TEXCOORD1; float4 o[3] : TEXCOORD2; };
struct SmaaBlendV { float4 p : SV_Position; float2 uv : TEXCOORD0; float4 o : TEXCOORD1; };
float4 corner(uint id, out float2 uv) {
    uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}
SmaaEdgeV vs_edges(uint id : SV_VertexID) {
    SmaaEdgeV o;
    o.p = corner(id, o.uv);
    SMAAEdgeDetectionVS(o.uv, o.o);
    return o;
}
SmaaWeightV vs_weights(uint id : SV_VertexID) {
    SmaaWeightV o;
    o.p = corner(id, o.uv);
    SMAABlendingWeightCalculationVS(o.uv, o.pix, o.o);
    return o;
}
SmaaBlendV vs_blend(uint id : SV_VertexID) {
    SmaaBlendV o;
    o.p = corner(id, o.uv);
    SMAANeighborhoodBlendingVS(o.uv, o.o);
    return o;
}
float4 smaa_edges(SmaaEdgeV i) : SV_Target { return float4(SMAALumaEdgeDetectionPS(i.uv, i.o, tex0), 0, 0); }
float4 smaa_weights(SmaaWeightV i) : SV_Target { return SMAABlendingWeightCalculationPS(i.uv, i.pix, i.o, tex0, tex1, tex2, 0); }
float4 smaa_blend(SmaaBlendV i) : SV_Target { return SMAANeighborhoodBlendingPS(i.uv, i.o, tex0, tex1); }
)";

constexpr DXGI_FORMAT kSmaaEdgeFormat = DXGI_FORMAT_R8G8_UNORM;
constexpr DXGI_FORMAT kSmaaWeightFormat = DXGI_FORMAT_R8G8B8A8_UNORM;

const std::string& SmaaHlsl() {
    static const std::string hlsl = std::string(kSmaaConfig) + kSmaaHlsl + kSmaaPasses;
    return hlsl;
}

// a lookup texture filled from data, left readable
bool D3D12Backend::CreateLookupTexture(ComPtr<ID3D12Resource>& r, DXGI_FORMAT fmt, uint32_t w, uint32_t h,
                                       uint32_t bpp, const uint8_t* data) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(fmt, w, h);
    D3D12_RESOURCE_STATES st = D3D12_RESOURCE_STATE_COPY_DEST;
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, st, nullptr, IID_PPV_ARGS(&r)))) {
        return false;
    }
    uint32_t row = w * bpp;
    uint32_t pitch = UploadPitch(row);
    Alloc a = Upload(uint64_t(pitch) * h, D3D12_TEXTURE_DATA_PLACEMENT_ALIGNMENT);
    for (uint32_t y = 0; y < h; y++) std::memcpy(a.cpu + size_t(y) * pitch, data + size_t(y) * row, row);
    D3D12_TEXTURE_COPY_LOCATION dl{r.Get(), D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    D3D12_TEXTURE_COPY_LOCATION sl{a.res, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    sl.PlacedFootprint.Offset = a.off;
    sl.PlacedFootprint.Footprint = {fmt, w, h, 1, pitch};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    Transition(r.Get(), st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return true;
}

bool D3D12Backend::EnsureSmaaLookups() {
    // smaa_textures.h: area 160 x 560 in two channels, search 64 x 16 in one
    static_assert(sizeof(kSmaaArea) == 160 * 560 * 2);
    static_assert(sizeof(kSmaaSearch) == 64 * 16);
    if (smaa_lut_[1]) return true;
    if (!CreateLookupTexture(smaa_lut_[0], DXGI_FORMAT_R8G8_UNORM, 160, 560, 2, kSmaaArea) ||
        !CreateLookupTexture(smaa_lut_[1], DXGI_FORMAT_R8_UNORM, 64, 16, 1, kSmaaSearch)) {
        smaa_lut_[0].Reset();
        smaa_lut_[1].Reset();
        return false;
    }
    return true;
}

// edges, blend weights, then the blended frame in fmt, at w x h, each with an RTV of its own
bool D3D12Backend::EnsureSmaaTargets(DXGI_FORMAT fmt, uint32_t w, uint32_t h) {
    if (smaa_[2] && smaa_w_ == w && smaa_h_ == h && smaa_fmt_ == fmt) return true;
    smaa_w_ = smaa_h_ = 0;
    const DXGI_FORMAT f[3] = {kSmaaEdgeFormat, kSmaaWeightFormat, fmt};
    for (int i = 0; i < 3; i++) {
        if (smaa_[i]) CurrentFrame().garbage.push_back(smaa_[i]);
        smaa_[i].Reset();
        if (smaa_rtv_[i] == UINT32_MAX) {
            if (free_rtv_.empty()) return false;
            smaa_rtv_[i] = free_rtv_.back();
            free_rtv_.pop_back();
        }
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(f[i], w, h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        smaa_state_[i] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, smaa_state_[i], nullptr,
                                                 IID_PPV_ARGS(&smaa_[i])))) {
            for (auto& r : smaa_) r.Reset();
            return false;
        }
        dev_->CreateRenderTargetView(smaa_[i].Get(), nullptr, Cpu(rtv_heap_.Get(), smaa_rtv_[i], rtv_inc_));
    }
    smaa_w_ = w;
    smaa_h_ = h;
    smaa_fmt_ = fmt;
    LOGI("d3d12: SMAA %ux%u", w, h);
    return true;
}

ID3D12Resource* D3D12Backend::Smaa(ID3D12Resource* src, DXGI_FORMAT fmt, uint32_t w, uint32_t h) {
    if (smaa_failed_) return nullptr;
    const char* hlsl = SmaaHlsl().c_str();
    if (!EnsurePassPipeline(hlsl, "vs_edges", "smaa_edges", kSmaaEdgeFormat, -1) ||
        !EnsurePassPipeline(hlsl, "vs_weights", "smaa_weights", kSmaaWeightFormat, -1) ||
        !EnsurePassPipeline(hlsl, "vs_blend", "smaa_blend", fmt, -1)) {
        LOGE("d3d12: SMAA's shaders did not compile, SMAA is off");
        smaa_failed_ = true;
        return nullptr;
    }
    if (!EnsureSmaaLookups() || !EnsureSmaaTargets(fmt, w, h)) return nullptr;
    float p[8] = {1.0f / w, 1.0f / h, float(w), float(h)};
    const float clear[4] = {};
    auto rtv = [&](int i) { return Cpu(rtv_heap_.Get(), smaa_rtv_[i], rtv_inc_); };
    // edge detection discards where there is no edge, so the edges start clear each frame
    Transition(smaa_[0].Get(), smaa_state_[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->ClearRenderTargetView(rtv(0), clear, 0, nullptr);
    ID3D12Resource* edges_in[3] = {src, nullptr, nullptr};
    const DXGI_FORMAT edges_fmt[3] = {fmt, fmt, fmt};
    PassWith(hlsl, "vs_edges", "smaa_edges", kSmaaEdgeFormat, rtv(0), w, h, edges_in, edges_fmt, p, -1);
    Transition(smaa_[0].Get(), smaa_state_[0], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(smaa_[1].Get(), smaa_state_[1], D3D12_RESOURCE_STATE_RENDER_TARGET);
    cl_->ClearRenderTargetView(rtv(1), clear, 0, nullptr);
    ID3D12Resource* weights_in[3] = {smaa_[0].Get(), smaa_lut_[0].Get(), smaa_lut_[1].Get()};
    const DXGI_FORMAT weights_fmt[3] = {kSmaaEdgeFormat, DXGI_FORMAT_R8G8_UNORM, DXGI_FORMAT_R8_UNORM};
    PassWith(hlsl, "vs_weights", "smaa_weights", kSmaaWeightFormat, rtv(1), w, h, weights_in, weights_fmt, p, -1);
    Transition(smaa_[1].Get(), smaa_state_[1], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Transition(smaa_[2].Get(), smaa_state_[2], D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource* blend_in[3] = {src, smaa_[1].Get(), nullptr};
    const DXGI_FORMAT blend_fmt[3] = {fmt, kSmaaWeightFormat, fmt};
    PassWith(hlsl, "vs_blend", "smaa_blend", fmt, rtv(2), w, h, blend_in, blend_fmt, p, -1);
    Transition(smaa_[2].Get(), smaa_state_[2], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    return smaa_[2].Get();
}

// Ambient occlusion from the scene's depth (after the reference's, SSAO or GTAO): occlusion, a blur across, then a
// blur down that multiplies it into the scene. Depth is reversed (1 near, 0 far, cleared far: the sky is far away).
const char* kAoHlsl = R"(
cbuffer A : register(b1) { float4 proj; float4 zp; float4 vp; float4 opt; float4 fog; float4 fogp; };
Texture2D<float> depth : register(t0);
Texture2D<float2> ao : register(t1);
Texture2D smoke : register(t2);  // the smoke drawn after the occlusion, its alpha (none bound: 0)
float Raw(int2 p) { return depth.Load(int3(p, 0)); }
float4 vs(uint id : SV_VertexID) : SV_Position { return float4(float2((id << 1) & 2, id & 2) * float2(2, -2) + float2(-1, 1), 0, 1); }
// view space position of a pixel. proj: 1 / scale xy, centre xy; zp: z = x / (depth - y); vp: viewport in pixels
float3 View(float2 px) {
    int2 p = clamp(int2(px), int2(vp.xy), int2(vp.xy + vp.zw) - 1);
    float z = zp.x / (Raw(p) - zp.y);
    float2 ndc = (p + 0.5 - vp.xy) / vp.zw * float2(2, -2) + float2(-1, 1);
    return float3((ndc - proj.zw) * proj.xy * z, z);
}
static const float kDither[16] = {0, 8, 2, 10, 12, 4, 14, 6, 3, 11, 1, 9, 15, 7, 13, 5};
// normal from the nearer neighbour each way: no bend over depth edges
float3 Normal(float2 px, float3 c) {
    float3 l = View(px - float2(1, 0)), r = View(px + float2(1, 0));
    float3 u = View(px - float2(0, 1)), d = View(px + float2(0, 1));
    float3 dx = abs(r.z - c.z) < abs(c.z - l.z) ? r - c : c - l;
    float3 dy = abs(d.z - c.z) < abs(c.z - u.z) ? d - c : c - u;
    return normalize(cross(dx, dy));
}
// opt: world radius, most pixels it may span; out: occlusion, view z
float2 occlusion(float4 pos : SV_Position) : SV_Target {
    float3 c = View(pos.xy);
    float2 rad = opt.x * 0.5 * vp.zw / (proj.xy * c.z);
    float span = max(rad.x, rad.y);
    if (span < 1) return float2(1, c.z);
    float3 n = Normal(pos.xy, c);
    float k = min(1, opt.y / span), R = opt.x * k;
    int2 cell = int2(pos.xy) & 3;
    float turn = kDither[cell.y * 4 + cell.x] * (6.2831853 / 16), a = 0;
    for (int i = 0; i < 16; i++) {
        float f = (i + 0.5) / 16, t = i * 2.3999632 + turn;
        float3 v = (View(pos.xy + float2(cos(t), sin(t)) * rad * (k * f)) - c) / R;
        float vv = dot(v, v), w = max(1 - vv, 0);
        a += w * w * w * max((dot(v, n) - 0.05) / (vv + 0.01), 0);
    }
    return float2(max(1 - a * 0.25, 0), c.z);
}
static const float kHalfPi = 1.5707963;
// GTAO (Jimenez 2016) at XeGTAO's high preset: 3 slices, 3 steps a side, squared step spread, falloff over the outer
// 61.5% of the radius, power 2.2
float2 gtao(float4 pos : SV_Position) : SV_Target {
    float3 c = View(pos.xy);
    float2 rad = opt.x * 0.5 * vp.zw / (proj.xy * c.z);
    float span = max(rad.x, rad.y);
    if (span < 1) return float2(1, c.z);
    float3 n = Normal(pos.xy, c);
    float3 v = normalize(-c);
    float k = min(1, opt.y / span), R = opt.x * k;
    int2 cell = int2(pos.xy) & 3;
    float slice_noise = kDither[cell.y * 4 + cell.x] / 16;
    float step_noise = kDither[cell.x * 4 + cell.y] / 16;
    float vis = 0;
    for (int s = 0; s < 3; s++) {
        float phi = (s + slice_noise) * (kHalfPi * 2 / 3);
        float3 dir = float3(cos(phi), sin(phi), 0);
        float2 omega = float2(dir.x, -dir.y) * rad * k;
        float3 ortho = dir - dot(dir, v) * v;
        float3 axis = normalize(cross(ortho, v));
        float3 pn = n - axis * dot(n, axis);
        float pn_len = max(length(pn), 1e-4);
        float cos_n = saturate(dot(pn, v) / pn_len);
        float an = sign(dot(ortho, pn)) * acos(cos_n);
        float2 low = float2(cos(an + kHalfPi), cos(an - kHalfPi));
        float2 hc = low;
        for (int j = 0; j < 3; j++) {
            float f = (j + step_noise) / 3;
            float2 off = omega * (f * f + 1.3 / length(omega));
            float3 d0 = View(pos.xy + off) - c;
            float3 d1 = View(pos.xy - off) - c;
            float2 len = max(float2(length(d0), length(d1)), 1e-4);
            float2 w = saturate((R - len) / (R * 0.615));
            float2 sc = float2(dot(d0, v), dot(d1, v)) / len;
            hc = max(hc, lerp(low, sc, w));
        }
        float h0 = an + clamp(-acos(hc.y) - an, -kHalfPi, kHalfPi);
        float h1 = an + clamp(acos(hc.x) - an, -kHalfPi, kHalfPi);
        float sin_n = sin(an);
        float arc0 = (cos_n + 2 * h0 * sin_n - cos(2 * h0 - an)) / 4;
        float arc1 = (cos_n + 2 * h1 * sin_n - cos(2 * h1 - an)) / 4;
        vis += pn_len * (arc0 + arc1);
    }
    return float2(pow(saturate(vis / 3), 2.2), c.z);
}
// opt.zw: step; 5 taps average the 4 pixel dither, depth edges left out
float Smooth(float2 pos, out float z) {
    int2 p = int2(pos), lo = int2(vp.xy), hi = int2(vp.xy + vp.zw) - 1;
    z = ao.Load(int3(p, 0)).y;
    float sum = 0, n = 0;
    for (int i = -2; i <= 2; i++) {
        float2 s = ao.Load(int3(clamp(p + i * int2(opt.zw), lo, hi), 0));
        float w = (abs(i) == 2 ? 0.5 : 1) * saturate(2 - abs(s.y - z) / (z * 0.02));
        sum += s.x * w;
        n += w;
    }
    return sum / n;
}
float2 occlusion_blur(float4 pos : SV_Position) : SV_Target {
    float z, a = Smooth(pos.xy, z);
    return float2(a, z);
}
float4 occlusion_apply(float4 pos : SV_Position) : SV_Target {
    float z, a = Smooth(pos.xy, z);
    // fog.x: strength, the share of the darkening kept (above 1 deepens it). fogp: the world's fog (start, end,
    // density, mode as D3DFOGMODE): the darkening fades as the fog covers the surface, so none shows through it
    float d = abs(z), seen = 1;
    if (fogp.w == 3 && fogp.y > fogp.x) seen = (fogp.y - d) / (fogp.y - fogp.x);
    if (fogp.w == 4 && fogp.y > fogp.x) {  // a vertex program's: linear by distance from the camera, not depth
        float2 ndc = (pos.xy - vp.xy) / vp.zw * float2(2, -2) + float2(-1, 1);
        float r = d * length(float3((ndc - proj.zw) * proj.xy, 1));
        seen = (fogp.y - r) / (fogp.y - fogp.x);
    }
    if (fogp.w == 1) seen = exp(-d * fogp.z);
    if (fogp.w == 2) seen = exp(-(d * fogp.z) * (d * fogp.z));
    // cubed: the darkening is laid over the colour already fogged, but belongs to the surface under the fog, whose
    // share is about seen; and dust drawn over thickens it more. Linear, a sandstorm's soldiers half into the fog
    // showed dark through the bright haze (user, 2026-11-18)
    seen = saturate(seen);
    seen = seen * seen * seen;
    // and where smoke will cover it, by its density: none shows through dense smoke
    // cubed: smoke that lets 40% of the trees through lets 6% of the darkening through; at the trees' own share the
    // AO's dark edges still stood out as soot through it (user, 2026-11-26)
    float clear = 1 - saturate(smoke.Load(int3(pos.xy, 0)).a);
    clear = clear * clear * clear;
    return float4(saturate(1 - (1 - a) * fog.x * seen * clear).xxx, 1);
}
)";

constexpr DXGI_FORMAT kAoFormat = DXGI_FORMAT_R16G16_FLOAT;
// the reach in world units (GameInfo::ao_radius, about 1.5 m: 80 Unreal units). Ghost Recon 2 is in metres: at 80 its
// AO looked 80 m out and found nothing to darken (user, 2026-11-21)
constexpr float kAoMaxSpan = 0.15f;  // most pixels the radius may span, as a share of the viewport height

bool D3D12Backend::EnsureAoTargets(uint32_t w, uint32_t h) {
    if (ao_[1] && ao_w_ == w && ao_h_ == h) return true;
    ao_w_ = ao_h_ = 0;
    for (int i = 0; i < 2; i++) {
        if (ao_[i]) CurrentFrame().garbage.push_back(ao_[i]);
        ao_[i].Reset();
        if (ao_rtv_[i] == UINT32_MAX) {
            if (free_rtv_.empty()) return false;
            ao_rtv_[i] = free_rtv_.back();
            free_rtv_.pop_back();
        }
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
        D3D12_RESOURCE_DESC td = Texture2DDesc(kAoFormat, w, h);
        td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
        ao_state_[i] = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td, ao_state_[i], nullptr,
                                                 IID_PPV_ARGS(&ao_[i])))) {
            ao_[0].Reset();
            ao_[1].Reset();
            return false;
        }
        dev_->CreateRenderTargetView(ao_[i].Get(), nullptr, Cpu(rtv_heap_.Get(), ao_rtv_[i], rtv_inc_));
    }
    ao_w_ = w;
    ao_h_ = h;
    return true;
}

// one pass over rect of a w x h target: t0 the scene's depth, t1 an occlusion target; multiply blends it into the scene
bool D3D12Backend::DrawAoPass(const char* entry, DXGI_FORMAT out, uint32_t samples, bool multiply,
                              D3D12_CPU_DESCRIPTOR_HANDLE rtv, ID3D12Resource* depth, ID3D12Resource* src,
                              const float c[kAoConstants], const D3D12_RECT& rect, uint32_t w, uint32_t h,
                              ID3D12Resource* mask, DXGI_FORMAT mask_fmt) {
    uint64_t seed = uint64_t(out) | uint64_t(samples) << 32 | uint64_t(multiply) << 40;
    uint64_t key = Hash(entry, std::strlen(entry), Hash(kAoHlsl, std::strlen(kAoHlsl), seed));
    auto& pso = blit_psos_[key];
    if (!pso) {
        uint64_t hash;
        ID3DBlob* vs = Compile(kAoHlsl, "vs", "vs_5_0", hash);
        ID3DBlob* ps = Compile(kAoHlsl, entry, "ps_5_0", hash);
        if (!vs || !ps) return false;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d = FullScreenPipelineDesc(vs, ps, out, samples);
        if (multiply) {
            // the alpha the game's blends read stays
            auto& b = d.BlendState.RenderTarget[0];
            b.BlendEnable = TRUE;
            b.SrcBlend = b.SrcBlendAlpha = D3D12_BLEND_ZERO;
            b.DestBlend = D3D12_BLEND_SRC_COLOR;
            b.DestBlendAlpha = D3D12_BLEND_ONE;
            b.BlendOp = b.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        }
        if (FAILED(dev_->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&pso)))) return false;
    }
    uint32_t slot = AllocSrvSlots(4);
    ID3D12Resource* reads[4] = {depth, src, mask, nullptr};  // t2: the smoke mask (its alpha), or none
    const DXGI_FORMAT formats[4] = {kDepthRead, kAoFormat, mask_fmt, kBgra};
    for (int i = 0; i < 4; i++) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sv{};
        sv.Format = reads[i] ? formats[i] : kBgra;
        sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sv.Texture2D.MipLevels = 1;
        dev_->CreateShaderResourceView(reads[i], &sv, Cpu(srv_heap_.Get(), slot + i, srv_inc_));
    }
    Alloc cb = Upload(256, 256);
    std::memcpy(cb.cpu, c, kAoConstants * sizeof(float));
    cl_->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &rect);
    DrawFullScreen(pso.Get(), cb.gpu, slot);
    return true;
}

// p: 1 / the projection's x and y scale, its x and y centre, its m32 and m22 (backend.h)
void D3D12Backend::Occlusion(const State& s, const float p[kOcclusionParams], const Surface* smoke, uint32_t stage) {
    Target* rt = FindTarget(s.rt, false);
    Target* ds = FindTarget(s.zs, true);
    // the frame's own scene only, views drawn to smaller targets are left
    if (!rt || !ds || rt->gw != guest_w_ || rt->gh != guest_h_ || ds->w != rt->w || ds->h != rt->h) {
        static int told = 0;
        if (told++ < 4)
            LOGR("d3d12: ambient occlusion skipped: target %08X %s %ux%u (guest %ux%u), depth %08X %s %ux%u, guest %ux%u",
                 s.rt.data, rt ? "found" : "missing", rt ? rt->w : 0, rt ? rt->h : 0, rt ? rt->gw : 0, rt ? rt->gh : 0,
                 s.zs.data, ds ? "found" : "missing", ds ? ds->w : 0, ds ? ds->h : 0, guest_w_, guest_h_);
        return;
    }
    const auto& v = s.viewport;
    float sc = float(rt->w) / rt->gw;
    D3D12_RECT rect{std::clamp<LONG>(LONG(v.x * sc), 0, rt->w), std::clamp<LONG>(LONG(v.y * sc), 0, rt->h),
                    std::clamp<LONG>(LONG((v.x + v.w) * sc), 0, rt->w), std::clamp<LONG>(LONG((v.y + v.h) * sc), 0, rt->h)};
    if (rect.right <= rect.left || rect.bottom <= rect.top) return;
    if (!EnsureAoTargets(rt->w, rt->h)) return;
    // view z = zp.x / (depth - zp.y), depth reversed: a w buffer stores scale (far - w) / w, a z buffer 1 - z / w
    float zp0 = scene_w_buffer_ ? scene_w_scale_ * scene_far_w_ : -p[4];
    float zp1 = scene_w_buffer_ ? -scene_w_scale_ : 1 - p[5];
    static bool told = false;
    if (!std::exchange(told, true)) LOGR("d3d12: ambient occlusion %s %ux%u, %u samples, %s buffer, projection %.4f %.4f, view z %.6f / (depth - %.8f)",
              p[9] ? "GTAO" : "SSAO", rt->w, rt->h, ds->samples, scene_w_buffer_ ? "w" : "z", 1 / p[0], 1 / p[1], zp0,
              zp1);
    ID3D12Resource* depth = Single(*ds, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (!depth) return;
    bound_rt_ = bound_ds_ = nullptr;
    float rw = float(rect.right - rect.left), rh = float(rect.bottom - rect.top);
    // the world's fog since the last occlusion, told in the log as it changes, then forgotten for the next frame's
    // (stage 1 only: stage 2 lays the kept constants; a mode change, or the first few ranges: Ghost Recon 2's moves)
    if (stage & 1) {
        static float told_fog[4] = {-1, -1, -1, -1};
        static bool told_program = false;
        static int told_ranges = 0;
        bool range = std::memcmp(told_fog, scene_fog_, sizeof(told_fog)) != 0;
        if (told_fog[3] != scene_fog_[3] || told_program != scene_program_fog_ || (range && told_ranges++ < 8)) {
            std::copy(std::begin(scene_fog_), std::end(scene_fog_), std::begin(told_fog));
            told_program = scene_program_fog_;
            LOGR("d3d12: ambient occlusion under fog mode %.0f, start %.1f, end %.1f, density %.6f%s", scene_fog_[3],
                 scene_fog_[0], scene_fog_[1], scene_fog_[2], scene_program_fog_ ? " (and vertex program fog)" : "");
        }
    }
    // kAoHlsl's proj, zp, vp, opt (radius, most pixels, blur step), fog (strength) and fogp
    float c[kAoConstants] = {p[0], p[1], p[2], p[3], zp0, zp1, 0, 0, float(rect.left), float(rect.top), rw, rh,
                             app::kGame.ao_radius, kAoMaxSpan * rh, 0, 0, app::Get().ao_strength / 100.0f, 0, 0, 0,
                             scene_fog_[0], scene_fog_[1], scene_fog_[2], scene_fog_[3]};
    std::fill(std::begin(scene_fog_), std::end(scene_fog_), 0.0f);
    scene_w_fixed_ = false;
    scene_program_fog_ = false;
    // stage 1 works the occlusion out (into ao_[1]) and keeps its constants; stage 2 lays the kept one over the scene
    // (with the smoke to come by then); 3 both at once (backend.h)
    if (stage & 1) {
        auto rtv = [&](int i) { return Cpu(rtv_heap_.Get(), ao_rtv_[i], rtv_inc_); };
        Transition(ao_[0].Get(), ao_state_[0], D3D12_RESOURCE_STATE_RENDER_TARGET);
        if (!DrawAoPass(p[9] ? "gtao" : "occlusion", kAoFormat, 1, false, rtv(0), depth, nullptr, c, rect, rt->w, rt->h))
            return;
        Transition(ao_[0].Get(), ao_state_[0], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        Transition(ao_[1].Get(), ao_state_[1], D3D12_RESOURCE_STATE_RENDER_TARGET);
        c[14] = 1;
        if (!DrawAoPass("occlusion_blur", kAoFormat, 1, false, rtv(1), depth, ao_[0].Get(), c, rect, rt->w, rt->h))
            return;
        Transition(ao_[1].Get(), ao_state_[1], D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        std::copy(c, c + kAoConstants, ao_kept_);
        ao_kept_rect_ = rect;
        ao_ready_ = true;
        binds_ = {};
    }
    if (!(stage & 2)) return;
    if (!ao_ready_) return;
    ao_ready_ = false;
    std::copy(ao_kept_, ao_kept_ + kAoConstants, c);
    rect = ao_kept_rect_;
    frame_ao_ = true;  // F8's frames.txt
    std::copy(c + 20, c + 24, frame_ao_fog_);
    // the smoke to come (d3d8.cpp SmokeMask): its alpha fades the darkening, read as one sample (MSAA: resolved)
    ID3D12Resource* mask = nullptr;
    DXGI_FORMAT mask_fmt = kBgra;
    if (smoke) {
        Target* mt = FindTarget(*smoke, false);
        if (mt && mt->w == rt->w && mt->h == rt->h) {
            mask = Single(*mt, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            mask_fmt = mt->fmt;
        }
        LOG_FIRST(1, "d3d12: smoke mask %08X %s", smoke->data, mask ? "read" : "missing");
    }
    Transition(rt->res.Get(), rt->state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    c[14] = 0;
    c[15] = 1;
    DrawAoPass("occlusion_apply", rt->fmt, rt->samples, true, Cpu(rtv_heap_.Get(), rt->view, rtv_inc_), depth,
               ao_[1].Get(), c, rect, rt->w, rt->h, mask, mask_fmt);
    rt->drawn = true;
    rt->one_fresh = false;
    rt->writes++;
    binds_ = {};
}

void D3D12Backend::BlitFrame(Target& t, ID3D12Resource* shown, DXGI_FORMAT out) {
    // the wide shape (app::WideAspect: 16:9, 16:10, 21:9, 32:9) when the console reports a widescreen display, else
    // 4:3; a game whose 2D is re-placed shows its menus and movies (frames without 3D) 4:3 as made. A shape other than
    // the output's is letterboxed or pillarboxed
    bool wide = app::Widescreen() && (!app::kGame.screen_2d || screen2d::Frame3D());
    float aspect = wide ? app::WideAspect() : 4.0f / 3.0f;
    float w = float(bb_w_);
    float h = float(bb_h_);
    float vw = std::min(w, h * aspect);
    float vh = vw / aspect;
    float uv[4] = {0, 0, 1, 1};
    D3D12_VIEWPORT vp{(w - vw) / 2, (h - vh) / 2, vw, vh, 0, 1};
    D3D12_RECT scissor{0, 0, LONG(bb_w_), LONG(bb_h_)};
    cl_->RSSetViewports(1, &vp);
    cl_->RSSetScissorRects(1, &scissor);
    binds_ = {};
    Blit(shown, t.fmt, uv, {.gamma = gamma_, .rtv = out});
}

void D3D12Backend::RenderUi() {
    std::lock_guard lock(app::UiLock());
    ImGui_ImplDX12_NewFrame();
    ImGui_ImplWin32_NewFrame();
    ImGui::NewFrame();
    app::DrawMenu(fps_);
    if (app::kGame.ui) app::kGame.ui(fps_);
    ImGui::Render();
    ID3D12DescriptorHeap* uh[] = {ui_heap_.Get()};
    cl_->SetDescriptorHeaps(1, uh);
    ImGui_ImplDX12_RenderDrawData(ImGui::GetDrawData(), cl_.Get());
}

void D3D12Backend::DrawFrame(Target* t, uint32_t bi) {
    // the frame as shown: SMAA's blend of it when on (its passes draw before the back buffer is bound)
    ID3D12Resource* shown = nullptr;
    if (t) {
        shown = Single(*t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);  // MSAA: its resolved copy
        if (shown && app::Get().smaa)
            if (ID3D12Resource* s = Smaa(shown, t->fmt, t->w, t->h)) shown = s;
    }
    D3D12_RESOURCE_STATES bs = D3D12_RESOURCE_STATE_PRESENT;
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_RENDER_TARGET);
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), kRtvCount + bi, rtv_inc_);
    float black[4] = {0, 0, 0, 1};
    // HDR10: an HDR10 back buffer takes only the HDR pass (the SDR pipelines are made for BGRA)
    if (hdr_out_) {
        if (EnsureOutTargets()) DrawHdrFrame(t, shown, rh);
        else cl_->ClearRenderTargetView(rh, black, 0, nullptr);
        Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_PRESENT);
        return;
    }
    cl_->ClearRenderTargetView(rh, black, 0, nullptr);
    cl_->OMSetRenderTargets(1, &rh, FALSE, nullptr);
    bound_rt_ = bound_ds_ = nullptr;
    if (t && shown) BlitFrame(*t, shown);
    RenderUi();
    Transition(bb_[bi].Get(), bs, D3D12_RESOURCE_STATE_PRESENT);
}

void D3D12Backend::ReleaseOldTextures() {
    constexpr uint64_t kSweepEvery = 60;    // presents between sweeps
    constexpr size_t kTexturesKept = 2048;  // no sweep below this many
    constexpr uint64_t kIdleFrames = 600;
    // textures unused for ten seconds go, levels stream theirs in and out
    if (presents_ % kSweepEvery != 0 || textures_.size() <= kTexturesKept) return;
    for (auto it = textures_.begin(); it != textures_.end();) {
        if (it->second.frame + kIdleFrames < presents_) {
            CurrentFrame().garbage.push_back(it->second.res);
            it = textures_.erase(it);
        } else {
            ++it;
        }
    }
}

void D3D12Backend::ResetFrame() {
    Frame& f = CurrentFrame();
    if (f.fence && fence_->GetCompletedValue() < f.fence) {
        auto perf_wait = PerfClock::now();
        WaitFence(f.fence);
        g_perf.wait += PerfMs(perf_wait);
    }
    f.alloc->Reset();
    f.garbage.clear();
    f.used = 0;
    f.srv = 0;
    cl_->Reset(f.alloc.Get(), nullptr);
    Begin();
}

void D3D12Backend::CountFps() {
    fps_n_++;
    auto now = std::chrono::steady_clock::now();
    double el = std::chrono::duration<double>(now - fps_t_).count();
    if (el >= 0.5) {
        fps_ = fps_n_ / el;
        fps_n_ = 0;
        fps_t_ = now;
    }
}

void LogPerf() {
    static PerfClock::time_point perf_start = PerfClock::now();
    static uint64_t perf_frames = 0;
    perf_frames++;
    double el = PerfMs(perf_start);
    if (el >= 1000.0) {
        Perf& p = g_perf;
        double n = double(perf_frames);
        double host = p.draw + p.clear + p.copy + p.present + p.sync;
        LOGR("perf: %.1f fps %.2f ms/frame | host %.2f (draw %.2f: assemble %.2f bind %.2f [check %.2f, upload %.2f] "
             "compile %.2f; clear %.2f copy %.2f sync %.2f present %.2f [swap %.2f wait %.2f]) other %.2f",
             n * 1000.0 / el, el / n, host / n, p.draw / n, p.assemble / n, p.bind / n, p.sig / n, p.texup / n,
             p.compile / n, p.clear / n, p.copy / n, p.sync / n, p.present / n, p.swap / n, p.wait / n,
             (el - host) / n);
        LOGR("perf: title thread per frame: recording %.2f ms, waiting %.2f ms (%.1f waits: read-back %.2f "
             "resource %.2f fence %.2f flush %.2f copy %.2f, next frame %.2f) | read-backs waited for: %.1f lock, "
             "%.1f NOOVERWRITE",
             g_perf_capture_ns.exchange(0) / n / 1e6, g_perf_wait_ns.exchange(0) / n / 1e6,
             g_perf_waits.exchange(0) / n, g_perf_wait_kind_ns[0].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[1].exchange(0) / n / 1e6, g_perf_wait_kind_ns[2].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[3].exchange(0) / n / 1e6, g_perf_wait_kind_ns[4].exchange(0) / n / 1e6,
             g_perf_wait_kind_ns[5].exchange(0) / n / 1e6, g_perf_sync_block.exchange(0) / n,
             g_perf_sync_late.exchange(0) / n);
        LOGR("perf: per frame %.0f draws (%.0f raw) %.0fk verts %.1f MB upload %.1f overflow | %.0f checks %.2f MB "
             "hashed | %.1f tex uploads %.2f MB, %.1f new tex, %.1f new targets, %.1f target uploads, %.1f shrinks, "
             "%.1f read-backs %.1f late | %llu shaders %llu psos this second",
             p.draws / n, p.raw / n, p.verts / n / 1000.0, p.upload / n / 1048576.0, p.overflow / n, p.sigs / n,
             p.sig_bytes / n / 1048576.0, p.texups / n, p.texup_bytes / n / 1048576.0, p.newtex / n,
             p.targets / n, p.rtups / n, p.shrinks / n, p.syncs / n, p.lates / n,
             (unsigned long long)p.shaders, (unsigned long long)p.psos);
        g_perf = Perf{};
        perf_start = PerfClock::now();
        perf_frames = 0;
    }
}

void D3D12Backend::Present(const Surface& front) {
    PerfScope perf_present{g_perf.present};
    flicker::EndFrame();
    LogHitch();
    if (front.data && presented_.insert(front.data & 0x0FFFFFFF).second && presented_.size() <= 8)
        LOGR("d3d12: presents %08X", front.data);  // the same memory with or without the cached bit
    SaveCaches(false);  // the pipeline library, now and then while new pipelines go in
    if (cap_) FinishCapture(front);
    if (!cap_left_ && g_capture.exchange(false) && CaptureOn()) {
        // XBE_CAPTURE_FRAMES: more frames (run_capture_long.bat: a moment hard to press F3 for, as Rainbow Six 3's
        // Abort, drawn once; 2026-12-14)
        cap_left_ = kCaptureFrames;
        if (const char* e = std::getenv("XBE_CAPTURE_FRAMES")) cap_left_ = std::clamp(std::atoi(e), 1, 600);
        cap_n_ = 0;
        SYSTEMTIME tm;
        GetLocalTime(&tm);
        snprintf(cap_stamp_, sizeof(cap_stamp_), "%02u%02u%02u", tm.wHour, tm.wMinute, tm.wSecond);
    }
    if (cap_left_) {
        cap_left_--;
        StartCapture();
    }
    UpdateHdrDisplay();
    ResizeSwap();
    Target* t = EnsureTarget(front, false);
    if (t && LatchCpuWrite(*t)) UploadTarget(*t, front);
    if (t) Resolve(*t);
    if (t) HistoryFrame(*t);
    if (g_frame_history.exchange(false)) SaveHistory();
    if (ramp_dirty_) UploadGammaRamp();
    Transition(lut_.Get(), lut_state_, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);

    // held (skipped_frame_): the last whole frame stays up while a draw's shader or pipeline is still being made
    auto now_t = std::chrono::steady_clock::now();
    // off (kFrameHold): on a mission's first play it held 300 frames in a minute, 4-5 in a row for each pipeline (20-30
    // ms each), the stutter the user saw at once (2026-12-13); at this frame rate a build spans several frames
    constexpr bool kFrameHold = false;
    bool hold = kFrameHold && skipped_frame_ && shown_ && now_t - shown_t_ < std::chrono::milliseconds(50);
    skipped_frame_ = false;
    if (hold) {
        static uint32_t held = 0;
        if (++held <= 10 || held % 100 == 0) LOGR("d3d12: frame held (a shader or pipeline still being made), %u so far", held);
    }
    uint32_t bi = swap_->GetCurrentBackBufferIndex();
    if (!hold) DrawFrame(t, bi);
    Submit(false);
    present_fence_[presents_ % (kFrames + 1)].store(fence_value_);
    DeliverReports();
    LogDebugMessages();
    bool vsync = app::Get().vsync;
    auto perf_swap = PerfClock::now();
    HRESULT present_hr = S_OK;
    if (!hold) {
        present_hr = swap_->Present(vsync ? 1 : 0, !vsync && tearing_ ? DXGI_PRESENT_ALLOW_TEARING : 0);
        shown_ = true;
        shown_t_ = now_t;
    }
    g_perf.swap += PerfMs(perf_swap);
    // the GPU lost (a driver reset, out of video memory): nothing more draws, the reason into a release log once
    if (FAILED(present_hr)) {
        static std::atomic<bool> told{false};
        if (!told.exchange(true))
            LOGR("d3d12: present failed %08lX, device removed reason %08lX", (unsigned long)present_hr,
                 (unsigned long)dev_->GetDeviceRemovedReason());
    }

    presents_++;
    presents_seen_.store(presents_);
    screen2d::EndFrame();
    texturedumper::EndFrameBoxes();
    frame_++;
    ReleaseOldTextures();
    ResetFrame();
    CountFps();
    if (diag::Perf()) LogPerf();
    ApplySettings();
}

// the slot is not reused before the caller's wait: the title runs at most one present ahead
void D3D12Backend::WaitGpuFrame(uint64_t n) {
    uint64_t fence = present_fence_[n % (kFrames + 1)].load();
    if (fence > fence_->GetCompletedValue()) fence_->SetEventOnCompletion(fence, nullptr);
}

void D3D12Backend::ApplySettings() {
    if (texturedumper::Update()) ReleasePackTextures();
    float want = app::RenderScale(guest_h_);
    bool remake = ext_ && ext_->Settings();
    uint32_t msaa = msaa_;
    if (app::Get().msaa != msaa_set_) {
        msaa_set_ = app::Get().msaa;
        msaa = Samples(msaa_set_);
    }
    if (std::fabs(want - scale_) > 1e-4f || remake || msaa != msaa_) {
        Flush();
        for (auto& [key, tg] : targets_) {
            (tg.depth ? free_dsv_ : free_rtv_).push_back(tg.view);
            if (tg.one_view != UINT32_MAX) free_dsv_.push_back(tg.one_view);
        }
        targets_.clear();
        scale_ = want;
        msaa_ = msaa;
        if (ext_) ext_->Reset(*this);
        bound_rt_ = bound_ds_ = nullptr;
    }
}

// the target resolved, then shrunk with o when it is not guest sized BGRA; res null on failure
D3D12Backend::CopySource D3D12Backend::PrepareCopySource(Target& t, const ShrinkOptions& o) {
    Resolve(t);
    // a multisampled target is read from its one sample copy
    ID3D12Resource* res = t.res.Get();
    D3D12_RESOURCE_STATES* st = &t.state;
    if (t.samples > 1) {
        res = Single(t, D3D12_RESOURCE_STATE_COPY_SOURCE);
        if (!res) return {nullptr, nullptr};
        st = &t.one_state;
    }
    CopySource out{res, nullptr};
    if (t.w != t.gw || t.h != t.gh || t.fmt != kBgra) {
        out.down = Shrink(res, *st, t.fmt, t.gw, t.gh, o);
        out.res = out.down.Get();
    } else {
        Transition(res, *st, D3D12_RESOURCE_STATE_COPY_SOURCE);
    }
    return out;
}

// long unused: the title freed it and other data is at this address now
bool D3D12Backend::TargetStale(uint32_t data) const {
    auto it = target_used_.find(data);
    uint64_t used = it == target_used_.end() ? 0 : it->second;
    return frame_ - used > kStaleFrames;
}

// a colour target by its address alone: the guest sized one, else one of another size there (SizedTargetKey)
static std::unordered_map<uint64_t, Target>::iterator ColourTargetAt(std::unordered_map<uint64_t, Target>& targets,
                                                                    uint32_t data) {
    auto it = targets.find(TargetMapKey(data, false));
    if (it != targets.end()) return it;
    for (auto i = targets.begin(); i != targets.end(); ++i)
        if (!i->second.depth && i->second.data == data) return i;
    return targets.end();
}

// the CPU reads a surface the GPU drew: bring the pixels back
void D3D12Backend::Sync(uint32_t data, uint32_t) {
    auto it = ColourTargetAt(targets_, data);
    if (it == targets_.end() || !it->second.drawn || TargetStale(data)) return;
    PerfScope perf_sync{g_perf.sync};
    g_perf.syncs++;
    if (diag::Perf()) {
        LOG_FIRST(16, "perf: read-back of %08X (%ux%u guest, %ux%u host)", data, it->second.gw, it->second.gh,
                  it->second.w, it->second.h);
    }
    Target& t = it->second;
    // src.down, when there is one, stays alive until ReadBack is done
    CopySource src = PrepareCopySource(t, {});
    if (!src.res) return;
    std::vector<uint8_t> px;
    if (!ReadBack(src.res, t.gw, t.gh, px)) return;
    // color targets are 32 bit linear in guest memory, the pitch rounds to 64 bytes
    uint32_t pitch = GuestPitch(t.gw);
    uint8_t* guest = static_cast<uint8_t*>(kernel::HostPtr(data));
    for (uint32_t y = 0; y < t.gh; y++) std::memcpy(guest + size_t(y) * pitch, &px[size_t(y) * t.gw * 4], t.gw * 4);
    t.read = std::move(px);
    t.drawn = false;
    t.sig = MemSig(t.data, t.bytes);
}

// A NOOVERWRITE lock: the console reads whatever the GPU has finished, so a surface locked every frame gets the newest
// finished copy (a frame or two old) and the CPU never waits on the GPU; one locked now and then still waits in Sync
void D3D12Backend::SyncLate(uint32_t data) {
    if (!DeliverLate(data)) Sync(data, 0);
    RecordLate(data);
}

bool D3D12Backend::DeliverLate(uint32_t data) {
    std::lock_guard lock(late_lock_);
    auto it = late_.find(data);
    if (it == late_.end()) return false;
    Late& l = it->second;
    uint64_t done = fence_->GetCompletedValue();
    uint64_t now = presents_seen_.load();
    int best = -1;
    for (int i = 0; i < kFrames; i++) {
        bool finished = l.fence[i] && l.fence[i] <= done;
        bool recent = now - l.frame[i] <= uint64_t(kFrames) + 1;
        bool newest = best < 0 || l.fence[i] > l.fence[best];
        if (finished && recent && newest) best = i;
    }
    if (best < 0) {
        if (diag::Perf()) {
            LOG_FIRST(16, "perf: late %08X nothing finished: done %llu now %llu, slots %llu/%llu %llu/%llu %llu/%llu",
                      data, (unsigned long long)done, (unsigned long long)now, (unsigned long long)l.fence[0],
                      (unsigned long long)l.frame[0], (unsigned long long)l.fence[1], (unsigned long long)l.frame[1],
                      (unsigned long long)l.fence[2], (unsigned long long)l.frame[2]);
        }
        return false;
    }
    if (l.fence[best] > l.delivered) {
        uint8_t* p = nullptr;
        // the last row is not padded to the pitch: a range to the end of the pitch fails to map
        D3D12_RANGE rr{0, size_t(l.row_pitch) * (l.gh - 1) + l.gw * 4};
        if (FAILED(l.rb[best]->Map(0, &rr, reinterpret_cast<void**>(&p)))) return false;
        uint32_t pitch = GuestPitch(l.gw);
        uint8_t* dst = static_cast<uint8_t*>(kernel::HostPtr(data));
        for (uint32_t y = 0; y < l.gh; y++) std::memcpy(dst + size_t(y) * pitch, p + size_t(y) * l.row_pitch, l.gw * 4);
        D3D12_RANGE none{0, 0};
        l.rb[best]->Unmap(0, &none);
        l.delivered = l.fence[best];
    }
    return true;
}

// a slot set for another size: its buffers go with the frame
void D3D12Backend::ResetLate(Late& l, const Target& t) {
    auto& garbage = CurrentFrame().garbage;
    for (auto& r : l.rb) {
        if (r) garbage.push_back(r);
    }
    if (l.down) garbage.push_back(l.down);
    l = Late{};
    l.gw = t.gw;
    l.gh = t.gh;
}

// the target as a guest sized BGRA copy source, shrunk into l.down when it is not one already
ID3D12Resource* D3D12Backend::PrepareLateSource(Target& t, Late& l) {
    ShrinkOptions reuse{.into = l.down.Get(), .into_state = l.down_state};
    CopySource src = PrepareCopySource(t, reuse);
    if (src.down) {
        l.down = src.down;
        l.down_state = D3D12_RESOURCE_STATE_COPY_SOURCE;
    }
    return src.res;
}

// src into the readback buffer of the slot, made on first use
void D3D12Backend::RecordLateCopy(Late& l, uint32_t slot, ID3D12Resource* src) {
    D3D12_RESOURCE_DESC rd = src->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &row_size, &bytes);
    if (!l.rb[slot]) {
        D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
        D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
        if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST,
                                                 nullptr, IID_PPV_ARGS(&l.rb[slot])))) {
            return;
        }
    }
    D3D12_TEXTURE_COPY_LOCATION dl{l.rb[slot].Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dl.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION sl{src, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    l.row_pitch = fp.Footprint.RowPitch;
    l.fence[slot] = fence_value_ + 1;  // the next Submit carries it
    l.frame[slot] = presents_;
    l.next = (slot + 1) % kFrames;
}

void D3D12Backend::RecordLate(uint32_t data) {
    auto it = ColourTargetAt(targets_, data);
    if (it == targets_.end() || TargetStale(data)) return;
    Target& t = it->second;
    PerfScope perf_sync{g_perf.sync};
    g_perf.lates++;
    // what DeliverLate or Sync left in guest memory is no CPU write to upload back
    t.sig = MemSig(t.data, t.bytes);
    t.read.clear();
    std::lock_guard lock(late_lock_);
    Late& l = late_[data];
    if (l.gw != t.gw || l.gh != t.gh) {
        if (diag::Perf()) LOG_FIRST(16, "perf: late %08X ring reset, %ux%u -> %ux%u", data, l.gw, l.gh, t.gw, t.gh);
        ResetLate(l, t);
    }
    // a copy for a later lock, unless the GPU is a whole ring behind
    uint32_t slot = l.next;
    if (l.fence[slot] > fence_->GetCompletedValue()) return;
    ID3D12Resource* src = PrepareLateSource(t, l);
    if (!src) return;
    RecordLateCopy(l, slot, src);
}

// filters src into a new w x h target, left as a copy source
ComPtr<ID3D12Resource> D3D12Backend::Shrink(ID3D12Resource* src, D3D12_RESOURCE_STATES& st, DXGI_FORMAT fmt,
                                            uint32_t w, uint32_t h, const ShrinkOptions& o) {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC td = Texture2DDesc(DXGI_FORMAT_B8G8R8A8_UNORM, w, h);
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv{};
    cv.Format = td.Format;
    ComPtr<ID3D12Resource> down = o.into;
    D3D12_RESOURCE_STATES down_state = o.into ? o.into_state : D3D12_RESOURCE_STATE_RENDER_TARGET;
    g_perf.shrinks++;
    if (free_rtv_.empty()) return nullptr;
    if (down) {
        Transition(down.Get(), down_state, D3D12_RESOURCE_STATE_RENDER_TARGET);
    } else if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &td,
                                                    D3D12_RESOURCE_STATE_RENDER_TARGET, &cv, IID_PPV_ARGS(&down)))) {
        return nullptr;
    }
    // borrows the next free view without taking it, only for this recording
    D3D12_CPU_DESCRIPTOR_HANDLE rh = Cpu(rtv_heap_.Get(), free_rtv_.back(), rtv_inc_);
    dev_->CreateRenderTargetView(down.Get(), nullptr, rh);
    Transition(src, st, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    SetBlitTarget(rh, w, h);
    float uv[4] = {0, 0, 1, 1};
    Blit(src, fmt, uv, {.alpha = true, .taps = o.taps, .mul = o.mul});
    Transition(down.Get(), down_state, D3D12_RESOURCE_STATE_COPY_SOURCE);
    return down;
}

// a BGRA copy source to the CPU, rows packed; waits for the GPU
bool D3D12Backend::ReadBack(ID3D12Resource* res, uint32_t w, uint32_t h, std::vector<uint8_t>& out) {
    D3D12_RESOURCE_DESC rd = res->GetDesc();
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp;
    UINT rows;
    UINT64 row_size;
    UINT64 bytes;
    dev_->GetCopyableFootprints(&rd, 0, 1, 0, &fp, &rows, &row_size, &bytes);
    ComPtr<ID3D12Resource> rb;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_READBACK};
    D3D12_RESOURCE_DESC bd = BufferDesc(bytes);
    if (FAILED(dev_->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&rb)))) {
        return false;
    }
    D3D12_TEXTURE_COPY_LOCATION dl{rb.Get(), D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    dl.PlacedFootprint = fp;
    D3D12_TEXTURE_COPY_LOCATION sl{res, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    cl_->CopyTextureRegion(&dl, 0, 0, 0, &sl, nullptr);
    Flush();
    uint8_t* p = nullptr;
    rb->Map(0, nullptr, reinterpret_cast<void**>(&p));
    out.resize(size_t(w) * h * 4);
    for (uint32_t y = 0; y < h; y++) std::memcpy(&out[size_t(y) * w * 4], p + size_t(y) * fp.Footprint.RowPitch, w * 4);
    rb->Unmap(0, nullptr);
    return true;
}

// BMP file and info header: byte offsets of the fields CapSave writes
constexpr int kBmpHeaderBytes = 54;
constexpr int kBmpFileSize = 2;
constexpr int kBmpPixelOffset = 10;
constexpr int kBmpInfoSize = 14;
constexpr int kBmpWidth = 18;
constexpr int kBmpHeight = 22;  // negative: rows top down
constexpr int kBmpPlanes = 26;
constexpr int kBmpBitCount = 28;
constexpr int kBmpImageSize = 34;
constexpr uint32_t kBmpInfoBytes = 40;

void D3D12Backend::CapSave(const CapImage& img, const char* name) {
    ComPtr<ID3D12Resource> down = Shrink(img.res, *img.state, img.fmt, img.w, img.h, {.mul = img.mul});
    std::vector<uint8_t> px;
    if (!down || !ReadBack(down.Get(), img.w, img.h, px)) return;
    FILE* f = _wfopen((cap_dir_ / (std::string(name) + ".bmp")).c_str(), L"wb");
    if (!f) return;
    uint8_t hd[kBmpHeaderBytes] = {'B', 'M'};  // BITMAPFILEHEADER and BITMAPINFOHEADER, top down 32 bit
    auto put = [&](int o, uint32_t v) { std::memcpy(hd + o, &v, 4); };
    put(kBmpFileSize, kBmpHeaderBytes + uint32_t(px.size()));
    put(kBmpPixelOffset, kBmpHeaderBytes);
    put(kBmpInfoSize, kBmpInfoBytes);
    put(kBmpWidth, img.w);
    put(kBmpHeight, uint32_t(-int32_t(img.h)));
    hd[kBmpPlanes] = 1;
    hd[kBmpBitCount] = 32;
    put(kBmpImageSize, uint32_t(px.size()));
    fwrite(hd, 1, kBmpHeaderBytes, f);
    fwrite(px.data(), 1, px.size(), f);
    fclose(f);
}

// a BGRA image, rows packed top down, as a 32 bit BMP
static void WriteBmp(const std::filesystem::path& path, uint32_t w, uint32_t h, const std::vector<uint8_t>& px) {
    FILE* f = _wfopen(path.c_str(), L"wb");
    if (!f) return;
    uint8_t hd[kBmpHeaderBytes] = {'B', 'M'};
    auto put = [&](int o, uint32_t v) { std::memcpy(hd + o, &v, 4); };
    put(kBmpFileSize, kBmpHeaderBytes + uint32_t(px.size()));
    put(kBmpPixelOffset, kBmpHeaderBytes);
    put(kBmpInfoSize, kBmpInfoBytes);
    put(kBmpWidth, w);
    put(kBmpHeight, uint32_t(-int32_t(h)));
    hd[kBmpPlanes] = 1;
    hd[kBmpBitCount] = 32;
    put(kBmpImageSize, uint32_t(px.size()));
    fwrite(hd, 1, kBmpHeaderBytes, f);
    fwrite(px.data(), 1, px.size(), f);
    fclose(f);
}

// each presented frame, its one sample copy shrunk to a quarter size into the ring
void D3D12Backend::HistoryFrame(Target& t) {
    bool ao = frame_ao_;
    frame_ao_ = false;
    if (t.depth || !t.w || !t.h) return;
    uint32_t w = std::max(t.w / 4, 1u), h = std::max(t.h / 4, 1u);
    if (w != hist_w_ || h != hist_h_) {
        for (auto& r : hist_) r.Reset();
        hist_w_ = w, hist_h_ = h, hist_n_ = 0;
    }
    ID3D12Resource* src = t.res.Get();
    D3D12_RESOURCE_STATES* st = &t.state;
    if (t.samples > 1) {
        src = Single(t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        st = &t.one_state;
        if (!src) return;
    }
    ComPtr<ID3D12Resource>& slot = hist_[hist_n_ % kHistory];
    ComPtr<ID3D12Resource> got = Shrink(src, *st, t.fmt, w, h, {.into = slot.Get(), .mul = t.range});
    if (!got) return;
    slot = got;
    HistInfo& info = hist_info_[hist_n_ % kHistory];
    info.present = presents_;
    info.ao = ao;
    std::copy(frame_ao_fog_, frame_ao_fog_ + 4, info.fog);
    hist_n_++;
}

void D3D12Backend::SaveHistory() {
    uint32_t n = std::min(hist_n_, kHistory);
    if (!n) return;
    SYSTEMTIME tm;
    GetLocalTime(&tm);
    char stamp[32];
    snprintf(stamp, sizeof(stamp), "%02u%02u%02u", tm.wHour, tm.wMinute, tm.wSecond);
    std::error_code ec;
    auto dir = app::ExeDir() / "frames" / stamp;
    std::filesystem::create_directories(dir, ec);
    FILE* txt = _wfopen((dir / "frames.txt").c_str(), L"w");
    for (uint32_t k = 0; k < n; k++) {  // oldest first: 000 .., the last the frame just presented
        uint32_t i = (hist_n_ - n + k) % kHistory;
        ID3D12Resource* r = hist_[i].Get();
        std::vector<uint8_t> px;
        if (!r || !ReadBack(r, hist_w_, hist_h_, px)) continue;
        char name[16];
        snprintf(name, sizeof(name), "%03u.bmp", k);
        WriteBmp(dir / name, hist_w_, hist_h_, px);
        // its brightness (mean of the colour channels, every 4th pixel), so the dark ones are found without opening them
        double sum = 0;
        size_t cnt = 0;
        for (size_t p = 0; p + 3 < px.size(); p += 16, cnt++) sum += (px[p] + px[p + 1] + px[p + 2]) / 3.0;
        const HistInfo& h = hist_info_[i];
        if (txt)
            fprintf(txt, "%03u present %llu brightness %.1f ao %s fog mode %.0f %.1f..%.1f\n", k,
                    (unsigned long long)h.present, cnt ? sum / cnt : 0.0, h.ao ? "on" : "off", h.fog[3], h.fog[0],
                    h.fog[1]);
    }
    if (txt) fclose(txt);
    LOGR("d3d12: last %u frames saved to %s (F8)", n, dir.string().c_str());
}

void D3D12Backend::CapSave(Target& t, const char* name, bool host) {
    const uint32_t w = host ? t.w : t.gw, h = host ? t.h : t.gh;
    DXGI_FORMAT fmt = t.depth ? kDepthRead : t.fmt;
    float mul = t.depth ? 1 : t.range;
    if (t.samples > 1) {  // its one sample copy
        ID3D12Resource* one = Single(t, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
        if (one) CapSave({.res = one, .state = &t.one_state, .fmt = fmt, .w = w, .h = h, .mul = mul}, name);
        return;
    }
    CapSave({.res = t.res.Get(), .state = &t.state, .fmt = fmt, .w = w, .h = h, .mul = mul}, name);
}

// the frame moves to another target: save the one it leaves
void D3D12Backend::CapStep(const Surface& rt) {
    uint32_t d = rt.header ? mem::VirtualFromPhysical(rt.data) : 0;
    if (d == cap_rt_) return;
    auto it = targets_.find(TargetMapKey(cap_rt_, false));
    if (cap_rt_ && it != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X", cap_i_, cap_rt_);
        CapSave(it->second, name);
    }
    auto z = targets_.find(TargetMapKey(cap_rt_, true));
    if (cap_rt_ && z != targets_.end()) {
        char name[32];
        snprintf(name, sizeof(name), "%04u_%08X_z", cap_i_, cap_rt_);
        CapSave(z->second, name);
    }
    cap_rt_ = d;
}

void D3D12Backend::Capture(Target& t, const char* tag, float mul) {
    if (!cap_) return;
    char name[32];
    snprintf(name, sizeof(name), "%04u_%s_%08X", cap_i_, tag, t.data);
    CapSave({.res = t.res.Get(), .state = &t.state, .fmt = t.fmt, .w = t.gw, .h = t.gh, .mul = mul}, name);
}

void D3D12Backend::SetGamma(const uint8_t* ramp) {
    std::memcpy(ramp_, ramp, sizeof(ramp_));
    ramp_dirty_ = true;
}

}  // namespace

std::unique_ptr<Backend> CreateBackend() { return std::make_unique<D3D12Backend>(); }

}  // namespace gpu

namespace gpu {
// The pipeline library is saved 10 s after the last new pipeline: through a mission new ones keep coming, and a
// first play's whole mission went unsaved (one save at 17 s, the menu's; 2026-12-15). Saved once more at the exit
void SaveCachesAtExit() {
    if (D3D12Backend::g_instance) D3D12Backend::g_instance->SaveCachesForExit();
}
}  // namespace gpu
