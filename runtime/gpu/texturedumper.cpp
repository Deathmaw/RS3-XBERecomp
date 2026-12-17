#include "gpu/texturedumper.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <atomic>
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <memory>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "app/app.h"
#include "core/log.h"
#include "gpu/shaders.h"

using Microsoft::WRL::ComPtr;

namespace gpu::texturedumper {

namespace {

namespace fs = std::filesystem;

// Watch: textures the game side looks out for, and when each was last drawn (ms, 0 never)
constexpr int kWatchMax = 8;
std::atomic<uint64_t> g_watch_key[kWatchMax];
std::atomic<int64_t> g_watch_ms[kWatchMax];
std::atomic<int> g_watch_n{0};
std::atomic<bool> g_watch_added{false};  // a watch added: every texture keyed again (Update)
std::atomic<bool> g_written{false};  // a game wrote pack images itself (PackWritten): listed at the next Update

constexpr size_t kKeyDigits = 16;
constexpr uint32_t kMaxSide = 16384;  // D3D12's 2D texture limit
constexpr uint32_t kDumpDds = 1;      // texture_dump_format
constexpr size_t kPaletteBytes = 256 * 4;
constexpr auto kSettle = std::chrono::milliseconds(500);  // files still being copied in
constexpr uint32_t kWatchRetry = 120;  // presents between tries while the pack folder is missing
constexpr DWORD kPackChanges = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                               FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE;

using Clock = std::chrono::steady_clock;

// the settings as Update latched them, the render thread's
struct Latched {
    bool replacing = false;
    bool dumping = false;
    uint32_t format = 0;
    bool operator==(const Latched&) const = default;
};

struct Pack {
    Latched set;
    uint32_t generation = 1;
    fs::path pack_dir;
    fs::path dump_dir;
    std::unordered_map<uint64_t, fs::path> files;  // by the key in their names; written by Update alone
    // every image found, with its group: an image under a folder named @name is in group name, used only while the
    // group is on (SetPackGroup); files holds those in use
    struct Found {
        uint64_t key;
        fs::path path;
        std::string group;
    };
    std::vector<Found> all;
    std::mutex groups_lock;
    std::unordered_map<std::string, bool> groups;  // on or off, as last set
    std::unordered_set<std::string> over;          // SetPackGroupOver's
    std::atomic<bool> groups_changed{false};
    HANDLE watch = INVALID_HANDLE_VALUE;           // changes under pack_dir
    uint32_t watch_tries = 0;
    std::optional<Clock::time_point> changed;      // the last change seen, not listed yet
    Clock::time_point own_until{};                 // folder notices before this are of Make's own writes
    std::once_flag worker;
    std::mutex lock;                               // everything below
    uint32_t revision = 0;                         // a load started before the pack was listed again is dropped
    std::condition_variable wake;
    std::deque<std::function<void()>> jobs;
    std::unordered_set<uint64_t> asked;
    std::unordered_map<uint64_t, std::optional<Image>> loaded;  // empty: the file did not load
    // the grouped images (@name folders), decoded once when the pack is listed and kept across group switches: a
    // group switched on draws its images at once, not the game's own until they load (Rainbow Six 3's tutorial
    // controller flickered in before its keyboard picture; 2026-12-09). By path; listing the pack again empties it
    std::unordered_map<std::wstring, Image> grouped;
    std::unordered_map<std::wstring, Image> made;  // Make's images, by path: ListPack takes them as loaded
    std::atomic<int> made_now{0};  // Make saved images: listed at once (UpdatePackFiles); 2 when all of a texture's are
    uint32_t listing = 0;  // grouped's: a decode started before the pack was listed again is dropped
    std::unordered_set<uint64_t> dumped;
    struct Maker {
        std::string file;
        MakeFn make;
        bool done = false;
    };
    std::unordered_map<uint64_t, std::vector<Maker>> makers;  // AddMaker's, by texture
    std::atomic<bool> any_makers{false};
};

Pack g;

// Worker

void Work() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    for (;;) {
        std::function<void()> job;
        {
            std::unique_lock l(g.lock);
            g.wake.wait(l, [] { return !g.jobs.empty(); });
            job = std::move(g.jobs.front());
            g.jobs.pop_front();
        }
        job();
    }
}

void Post(std::function<void()> job) {
    std::call_once(g.worker, [] { std::thread(Work).detach(); });
    {
        std::lock_guard l(g.lock);
        g.jobs.push_back(std::move(job));
    }
    g.wake.notify_one();
}

// Formats

DXGI_FORMAT UploadFormat(Host h) {
    switch (h) {
        case Host::BGRA8: return DXGI_FORMAT_B8G8R8A8_UNORM;
        case Host::BC1: return DXGI_FORMAT_BC1_UNORM;
        case Host::BC2: return DXGI_FORMAT_BC2_UNORM;
        case Host::BC3: return DXGI_FORMAT_BC3_UNORM;
        default: return DXGI_FORMAT_UNKNOWN;
    }
}

bool Uncompressed(DXGI_FORMAT f) { return f == DXGI_FORMAT_B8G8R8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM; }

struct LevelShape {
    uint32_t pitch;
    uint32_t rows;
};

// pitch 0: a format packs cannot use
LevelShape Shape(DXGI_FORMAT f, uint32_t w, uint32_t h) {
    uint32_t blocks_x = std::max(1u, (w + 3) / 4);
    uint32_t blocks_y = std::max(1u, (h + 3) / 4);
    switch (f) {
        case DXGI_FORMAT_BC1_UNORM: return {blocks_x * 8, blocks_y};
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC7_UNORM: return {blocks_x * 16, blocks_y};
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM: return {w * 4, h};
        default: return {0, 0};
    }
}

uint32_t FullChain(uint32_t w, uint32_t h) {
    uint32_t n = 1;
    while ((std::max(w, h) >> n) > 0) n++;
    return n;
}

// Names

// the 16 hex digit part of a name such as 256x256_0123456789abcdef_DXT1, 0 without one
uint64_t KeyInName(const std::wstring& stem) {
    size_t start = 0;
    while (start < stem.size()) {
        size_t end = std::min(stem.find(L'_', start), stem.size());
        std::wstring part = stem.substr(start, end - start);
        if (part.size() == kKeyDigits && part.find_first_not_of(L"0123456789abcdefABCDEF") == std::wstring::npos) {
            return std::wcstoull(part.c_str(), nullptr, 16);
        }
        start = end + 1;
    }
    return 0;
}

std::string DumpName(uint64_t key, const TextureDesc& d, const char* extension) {
    char name[96];
    std::snprintf(name, sizeof(name), "%ux%u_%016llx_%s.%s", d.width, d.height, static_cast<unsigned long long>(key),
                  Format(d.format).name, extension);
    return name;
}

std::string Utf8(const fs::path& p) {
    std::u8string s = p.u8string();
    return std::string(s.begin(), s.end());
}

// the images in use: those in no group and those of the groups on
void ChooseFiles() {
    g.files.clear();
    std::lock_guard l(g.groups_lock);
    // the over groups' images first (SetPackGroupOver), then the rest: the first chosen for a texture stays
    for (int pass = 0; pass < 2; pass++)
        for (const auto& f : g.all) {
            if ((pass == 0) != (g.over.count(f.group) != 0)) continue;
            if (!f.group.empty()) {
                auto on = g.groups.find(f.group);
                if (on == g.groups.end() || !on->second) continue;
            }
            g.files.emplace(f.key, f.path);
        }
}

void LoadGrouped(const fs::path& path, uint32_t listing);

void ListPack(const fs::path& dir, bool keep_made) {
    g.all.clear();
    std::error_code ec;
    fs::recursive_directory_iterator it(dir, ec);
    for (; !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        const fs::path& p = it->path();
        bool image = _wcsicmp(p.extension().c_str(), L".dds") == 0 || _wcsicmp(p.extension().c_str(), L".png") == 0;
        uint64_t key = image ? KeyInName(p.stem().wstring()) : 0;
        if (!key) continue;
        // the nearest folder named @something below dir is its group
        std::string group;
        for (fs::path up = p.parent_path(); up != dir && up.has_relative_path(); up = up.parent_path()) {
            std::string name = Utf8(up.filename());
            if (!name.empty() && name[0] == '@') {
                group = name.substr(1);
                break;
            }
        }
        g.all.push_back({key, p, group});
    }
    ChooseFiles();
    LOGR("texture pack: %zu images in %s, %zu in use", g.all.size(), Utf8(dir).c_str(), g.files.size());
    uint32_t listing;
    {
        std::lock_guard l(g.lock);
        g.grouped.clear();
        listing = ++g.listing;
    }
    // Make's images, copied: an image made first is listed again once the rest are made (keep_made false)
    std::unordered_map<std::wstring, Image> made;
    {
        std::lock_guard l(g.lock);
        if (keep_made) made = g.made;
        else made.swap(g.made);
    }
    for (const auto& f : g.all) {
        if (f.group.empty()) continue;
        auto it = made.find(f.path.lexically_normal().wstring());
        if (it != made.end()) {  // just made: no reading it back
            std::lock_guard l(g.lock);
            g.grouped[f.path.wstring()] = std::move(it->second);
            continue;
        }
        Post([path = f.path, listing] { LoadGrouped(path, listing); });
    }
}

// DDS files

constexpr uint32_t FourCC(const char (&s)[5]) {
    return uint32_t(uint8_t(s[0])) | uint32_t(uint8_t(s[1])) << 8 | uint32_t(uint8_t(s[2])) << 16 |
           uint32_t(uint8_t(s[3])) << 24;
}

// "DDS " then DDS_HEADER, byte offsets from the file start; DDS_HEADER_DXT10 follows when the FourCC is DX10
constexpr uint32_t kDdsMagic = FourCC("DDS ");
constexpr size_t kDdsSize = 4;
constexpr size_t kDdsFlags = 8;
constexpr size_t kDdsHeight = 12;
constexpr size_t kDdsWidth = 16;
constexpr size_t kDdsPitch = 20;
constexpr size_t kDdsMipCount = 28;
constexpr size_t kDdsPixelSize = 76;
constexpr size_t kDdsPixelFlags = 80;
constexpr size_t kDdsFourCC = 84;
constexpr size_t kDdsBitCount = 88;
constexpr size_t kDdsRedMask = 92;
constexpr size_t kDdsGreenMask = 96;
constexpr size_t kDdsBlueMask = 100;
constexpr size_t kDdsAlphaMask = 104;
constexpr size_t kDdsCaps = 108;
constexpr size_t kDdsHeaderBytes = 128;
constexpr size_t kDx10Format = 128;
constexpr size_t kDx10HeaderBytes = 148;

// DDS_HEADER field values
constexpr uint32_t kDdsHeaderSize = 124;
constexpr uint32_t kDdsPixelFormatSize = 32;
constexpr uint32_t kDdsdRequired = 0x1007;  // caps, height, width, pixel format
constexpr uint32_t kDdsdPitch = 0x8;
constexpr uint32_t kDdsdMipCount = 0x20000;
constexpr uint32_t kDdsdLinearSize = 0x80000;
constexpr uint32_t kDdpfAlphaPixels = 0x1;
constexpr uint32_t kDdpfFourCC = 0x4;
constexpr uint32_t kDdpfRgb = 0x40;
constexpr uint32_t kCapsComplex = 0x8;
constexpr uint32_t kCapsTexture = 0x1000;
constexpr uint32_t kCapsMipmap = 0x400000;
constexpr uint32_t kRedOfBgra = 0x00FF0000;
constexpr uint32_t kGreenMask = 0x0000FF00;
constexpr uint32_t kBlueOfBgra = 0x000000FF;
constexpr uint32_t kRedOfRgba = 0x000000FF;
constexpr uint32_t kAlphaMask = 0xFF000000;

uint32_t Read32(const std::vector<uint8_t>& b, size_t at) {
    uint32_t v;
    std::memcpy(&v, &b[at], 4);
    return v;
}

void Write32(std::vector<uint8_t>& b, size_t at, uint32_t v) { std::memcpy(&b[at], &v, 4); }

// data: where level 0 starts
DXGI_FORMAT DdsFormat(const std::vector<uint8_t>& f, size_t& data) {
    data = kDdsHeaderBytes;
    uint32_t flags = Read32(f, kDdsPixelFlags);
    uint32_t cc = Read32(f, kDdsFourCC);
    if (flags & kDdpfFourCC) {
        if (cc == FourCC("DXT1")) return DXGI_FORMAT_BC1_UNORM;
        if (cc == FourCC("DXT3")) return DXGI_FORMAT_BC2_UNORM;
        if (cc == FourCC("DXT5")) return DXGI_FORMAT_BC3_UNORM;
        if (cc != FourCC("DX10") || f.size() < kDx10HeaderBytes) return DXGI_FORMAT_UNKNOWN;
        data = kDx10HeaderBytes;
        auto dx10 = DXGI_FORMAT(Read32(f, kDx10Format));
        return Shape(dx10, 1, 1).pitch ? dx10 : DXGI_FORMAT_UNKNOWN;
    }
    if (!(flags & kDdpfRgb) || Read32(f, kDdsBitCount) != 32) return DXGI_FORMAT_UNKNOWN;
    uint32_t red = Read32(f, kDdsRedMask);
    if (red == kRedOfBgra) return DXGI_FORMAT_B8G8R8A8_UNORM;
    return red == kRedOfRgba ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_UNKNOWN;
}

// X8R8G8B8 and the like: alpha bytes left undefined
void MakeOpaque(Image& img) {
    for (Level& l : img.levels) {
        for (size_t i = 3; i < l.px.size(); i += 4) l.px[i] = 0xFF;
    }
}

bool ReadDds(const fs::path& path, Image& img) {
    std::ifstream in(path, std::ios::binary);
    std::vector<uint8_t> f{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
    if (f.size() < kDdsHeaderBytes || Read32(f, 0) != kDdsMagic) return false;
    size_t at = 0;
    img.format = DdsFormat(f, at);
    img.width = Read32(f, kDdsWidth);
    img.height = Read32(f, kDdsHeight);
    if (img.format == DXGI_FORMAT_UNKNOWN || !img.width || !img.height) return false;
    if (img.width > kMaxSide || img.height > kMaxSide) return false;
    uint32_t mips = Read32(f, kDdsFlags) & kDdsdMipCount ? Read32(f, kDdsMipCount) : 1;
    uint32_t levels = std::clamp(mips, 1u, FullChain(img.width, img.height));
    for (uint32_t l = 0; l < levels; l++) {
        LevelShape s = Shape(img.format, std::max(img.width >> l, 1u), std::max(img.height >> l, 1u));
        size_t bytes = size_t(s.pitch) * s.rows;
        if (at + bytes > f.size()) break;  // short file: the levels it holds
        img.levels.push_back({std::vector<uint8_t>(f.begin() + at, f.begin() + at + bytes), s.pitch});
        at += bytes;
    }
    uint32_t flags = Read32(f, kDdsPixelFlags);
    if (!(flags & kDdpfFourCC) && !(flags & kDdpfAlphaPixels)) MakeOpaque(img);
    return !img.levels.empty();
}

std::vector<uint8_t> DdsHeader(const Image& img) {
    std::vector<uint8_t> h(kDdsHeaderBytes);
    bool bc = !Uncompressed(img.format);
    uint32_t levels = uint32_t(img.levels.size());
    const Level& top = img.levels[0];
    Write32(h, 0, kDdsMagic);
    Write32(h, kDdsSize, kDdsHeaderSize);
    Write32(h, kDdsFlags, kDdsdRequired | kDdsdMipCount | (bc ? kDdsdLinearSize : kDdsdPitch));
    Write32(h, kDdsHeight, img.height);
    Write32(h, kDdsWidth, img.width);
    Write32(h, kDdsPitch, bc ? uint32_t(top.px.size()) : top.pitch);
    Write32(h, kDdsMipCount, levels);
    Write32(h, kDdsPixelSize, kDdsPixelFormatSize);
    Write32(h, kDdsCaps, kCapsTexture | (levels > 1 ? kCapsComplex | kCapsMipmap : 0));
    if (bc) {
        uint32_t cc = FourCC("DXT1");
        if (img.format == DXGI_FORMAT_BC2_UNORM) cc = FourCC("DXT3");
        if (img.format == DXGI_FORMAT_BC3_UNORM) cc = FourCC("DXT5");
        Write32(h, kDdsPixelFlags, kDdpfFourCC);
        Write32(h, kDdsFourCC, cc);
        return h;
    }
    Write32(h, kDdsPixelFlags, kDdpfRgb | kDdpfAlphaPixels);
    Write32(h, kDdsBitCount, 32);
    Write32(h, kDdsRedMask, kRedOfBgra);
    Write32(h, kDdsGreenMask, kGreenMask);
    Write32(h, kDdsBlueMask, kBlueOfBgra);
    Write32(h, kDdsAlphaMask, kAlphaMask);
    return h;
}

void WriteDds(const fs::path& path, const Image& img) {
    std::error_code ec;
    if (fs::exists(path, ec)) return;
    std::ofstream out(path, std::ios::binary);
    std::vector<uint8_t> header = DdsHeader(img);
    out.write(reinterpret_cast<const char*>(header.data()), std::streamsize(header.size()));
    for (const Level& l : img.levels) {
        out.write(reinterpret_cast<const char*>(l.px.data()), std::streamsize(l.px.size()));
    }
    if (!out) LOGE("texture dump: %s not written", Utf8(path).c_str());
}

// PNG and other WIC files

IWICImagingFactory* Wic() {
    static ComPtr<IWICImagingFactory> wic;  // the worker's
    if (!wic) CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    return wic.Get();
}

// level 0 as BGRA: WIC's DDS decoder unpacks the BC formats
HRESULT LevelZeroBitmap(IWICImagingFactory* wic, const Image& img, std::vector<uint8_t>& dds,
                        ComPtr<IWICBitmapSource>& out) {
    const Level& top = img.levels[0];
    if (Uncompressed(img.format)) {
        ComPtr<IWICBitmap> bitmap;
        HRESULT hr = wic->CreateBitmapFromMemory(img.width, img.height, GUID_WICPixelFormat32bppBGRA, top.pitch,
                                                 UINT(top.px.size()), const_cast<BYTE*>(top.px.data()), &bitmap);
        out = bitmap;
        return hr;
    }
    Image first{img.format, img.width, img.height, {top}};
    dds = DdsHeader(first);
    dds.insert(dds.end(), top.px.begin(), top.px.end());
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    HRESULT hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromMemory(dds.data(), DWORD(dds.size()));
    if (SUCCEEDED(hr)) {
        hr = wic->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &out);
    return hr;
}

void WritePng(const fs::path& path, const Image& img) {
    std::error_code ec;
    if (fs::exists(path, ec)) return;
    IWICImagingFactory* wic = Wic();
    std::vector<uint8_t> dds;  // the source reads it until the frame is written
    ComPtr<IWICBitmapSource> bgra;
    ComPtr<IWICStream> file;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
    HRESULT hr = wic ? LevelZeroBitmap(wic, img, dds, bgra) : E_FAIL;
    if (SUCCEEDED(hr)) hr = wic->CreateStream(&file);
    if (SUCCEEDED(hr)) hr = file->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
    if (SUCCEEDED(hr)) hr = encoder->Initialize(file.Get(), WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
    if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
    if (SUCCEEDED(hr)) hr = frame->SetSize(img.width, img.height);
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
    if (SUCCEEDED(hr)) hr = frame->WriteSource(bgra.Get(), nullptr);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = encoder->Commit();
    if (FAILED(hr)) LOGE("texture dump: %s not written (0x%08lx)", Utf8(path).c_str(), static_cast<unsigned long>(hr));
}

bool ReadPng(const fs::path& path, Image& img) {
    IWICImagingFactory* wic = Wic();
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICBitmapSource> bgra;
    HRESULT hr = wic ? S_OK : E_FAIL;
    if (SUCCEEDED(hr)) {
        hr = wic->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand,
                                            &decoder);
    }
    if (SUCCEEDED(hr)) hr = decoder->GetFrame(0, &frame);
    if (SUCCEEDED(hr)) hr = WICConvertBitmapSource(GUID_WICPixelFormat32bppBGRA, frame.Get(), &bgra);
    UINT w = 0;
    UINT h = 0;
    if (SUCCEEDED(hr)) hr = bgra->GetSize(&w, &h);
    if (FAILED(hr) || !w || !h || w > kMaxSide || h > kMaxSide) return false;
    Level top{std::vector<uint8_t>(size_t(w) * h * 4), w * 4};
    if (FAILED(bgra->CopyPixels(nullptr, top.pitch, UINT(top.px.size()), top.px.data()))) return false;
    img.format = DXGI_FORMAT_B8G8R8A8_UNORM;
    img.width = w;
    img.height = h;
    img.levels.push_back(std::move(top));
    return true;
}

// Mipmaps

// one 2x2 box of src, its far row and column clamped to the level's edge
void AverageBox(const Level& src, uint32_t w, uint32_t h, uint32_t x, uint32_t y, uint8_t* out) {
    const uint8_t* row0 = &src.px[size_t(y * 2) * src.pitch];
    const uint8_t* row1 = &src.px[size_t(std::min(y * 2 + 1, h - 1)) * src.pitch];
    uint32_t x0 = x * 2 * 4;
    uint32_t x1 = std::min(x * 2 + 1, w - 1) * 4;
    for (uint32_t c = 0; c < 4; c++) {
        uint32_t sum = row0[x0 + c] + row0[x1 + c] + row1[x0 + c] + row1[x1 + c];
        out[c] = uint8_t((sum + 2) / 4);
    }
}

// a level with only level 0 gets a box filtered chain, so a bigger image does not shimmer at a distance
void AddMipmaps(Image& img) {
    if (img.levels.size() > 1 || !Uncompressed(img.format)) return;
    uint32_t w = img.width;
    uint32_t h = img.height;
    while (w > 1 || h > 1) {
        uint32_t half_w = std::max(w / 2, 1u);
        uint32_t half_h = std::max(h / 2, 1u);
        Level next{std::vector<uint8_t>(size_t(half_w) * half_h * 4), half_w * 4};
        for (uint32_t y = 0; y < half_h; y++) {
            uint8_t* row = &next.px[size_t(y) * next.pitch];
            for (uint32_t x = 0; x < half_w; x++) AverageBox(img.levels.back(), w, h, x, y, row + x * 4);
        }
        img.levels.push_back(std::move(next));
        w = half_w;
        h = half_h;
    }
}

// Loading

void Load(uint64_t key, const fs::path& path, uint32_t revision) {
    Image img;
    bool dds = _wcsicmp(path.extension().c_str(), L".dds") == 0;
    bool ok = dds ? ReadDds(path, img) : ReadPng(path, img);
    // a BC texture's top level is whole blocks
    if (ok && !Uncompressed(img.format) && ((img.width | img.height) & 3)) ok = false;
    if (ok) {
        AddMipmaps(img);
    } else {
        LOGE("texture pack: %s did not load", Utf8(path).c_str());
    }
    std::lock_guard l(g.lock);
    if (revision != g.revision) return;
    if (ok) {
        g.loaded[key] = std::move(img);
    } else {
        g.loaded[key] = std::nullopt;
    }
}

void LoadGrouped(const fs::path& path, uint32_t listing) {
    Image img;
    bool dds = _wcsicmp(path.extension().c_str(), L".dds") == 0;
    bool ok = dds ? ReadDds(path, img) : ReadPng(path, img);
    if (ok && !Uncompressed(img.format) && ((img.width | img.height) & 3)) ok = false;
    if (!ok) return;  // Take loads it as any other, and says so
    AddMipmaps(img);
    std::lock_guard l(g.lock);
    if (listing == g.listing) g.grouped[path.wstring()] = std::move(img);
}

Image Decode(const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    Image img;
    img.format = UploadFormat(Format(d.format).host);
    img.width = d.width;
    img.height = d.height;
    img.levels.resize(d.levels);
    for (uint32_t l = 0; l < d.levels; l++) {
        Level& level = img.levels[l];
        DecodeLevel(d, l, 0, guest, palette, level.px, level.pitch);
    }
    return img;
}

// the settings into g.set; false when none changed
bool LatchSettings() {
    const app::Settings& s = app::Get();
    Latched now{s.custom_textures, s.dump_textures, s.texture_dump_format};
    if (now == g.set) return false;
    g.set = now;
    fs::path root = app::ExeDir() / "textures";
    g.pack_dir = root / "replacement";
    if (now.dumping) {
        g.dump_dir = root / "dumps";
        std::error_code ec;
        fs::create_directories(g.dump_dir, ec);
        fs::create_directories(g.pack_dir, ec);  // ready for the edited images
        LOGR("texture dump: %s into %s", now.format == kDumpDds ? "DDS" : "PNG", Utf8(g.dump_dir).c_str());
    }
    // a texture dumped in the other format is dumped again
    std::lock_guard l(g.lock);
    g.dumped.clear();
    return true;
}

// the pack folder's change handle, tried again now and then while the folder is missing; once made the pack is
// listed at once
void EnsureWatch() {
    if (g.watch != INVALID_HANDLE_VALUE || g.watch_tries++ % kWatchRetry) return;
    g.watch = FindFirstChangeNotificationW(g.pack_dir.c_str(), TRUE, kPackChanges);
    if (g.watch != INVALID_HANDLE_VALUE) g.changed = Clock::time_point{};
}

void NoteFolderChange(Clock::time_point now) {
    if (g.watch == INVALID_HANDLE_VALUE || WaitForSingleObject(g.watch, 0) != WAIT_OBJECT_0) return;
    if (now >= g.own_until) g.changed = now;  // else the notice of Make's own writes, already listed
    if (FindNextChangeNotification(g.watch)) return;
    FindCloseChangeNotification(g.watch);  // the folder went away
    g.watch = INVALID_HANDLE_VALUE;
}

// lists the pack once its folder is watched, then again once its files changed and settled; true when listed
bool UpdatePackFiles() {
    Clock::time_point now = Clock::now();
    EnsureWatch();
    NoteFolderChange(now);
    // images Make saved: listed now, not once the folder settles; the notice of those writes is ours, dropped
    int made_now = g.made_now.exchange(0);
    if (made_now) {
        if (g.watch != INVALID_HANDLE_VALUE && WaitForSingleObject(g.watch, 0) == WAIT_OBJECT_0)
            FindNextChangeNotification(g.watch);
        g.changed = now - kSettle;
        g.own_until = now + std::chrono::seconds(1);  // the notice of those writes came late (measured 0.5 s)
    }
    // a game's own writes (Rainbow Six 3's key icons, drawn just after a Make: inside own_until, their notice was
    // dropped and the keys showed only from the next level, 2026-12-14)
    if (g_written.exchange(false)) g.changed = now - kSettle;
    if (!g.changed || now - *g.changed < kSettle) return false;
    g.changed.reset();
    ListPack(g.pack_dir, made_now == 1);
    std::lock_guard l(g.lock);
    g.revision++;
    g.asked.clear();
    g.loaded.clear();
    return true;
}

}  // namespace

void SetPackGroupOver(const char* name) {
    std::lock_guard l(g.groups_lock);
    if (g.over.insert(name).second) g.groups_changed = true;
}

void SetPackGroup(const char* name, bool on) {
    std::lock_guard l(g.groups_lock);
    auto it = g.groups.find(name);
    if (it != g.groups.end() && it->second == on) return;
    g.groups[name] = on;
    g.groups_changed = true;
}

bool Update() {
    bool changed = LatchSettings();
    bool reloaded = g.set.replacing && UpdatePackFiles();
    // a group switched: the images in use chosen again, and the textures that had one (or now have one) made again
    if (g.set.replacing && g.groups_changed.exchange(false)) {
        ChooseFiles();
        std::lock_guard l(g.lock);
        g.revision++;
        g.asked.clear();
        g.loaded.clear();
        reloaded = true;
    }
    if (changed || reloaded || g_watch_added.exchange(false)) g.generation++;
    return reloaded;
}

uint32_t Generation() { return g.generation; }

void PackWritten() { g_written = true; }

bool Replacing() { return g.set.replacing && !g.files.empty(); }

namespace {
int64_t WatchNowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
}  // namespace

void Watch(uint64_t key) {
    int n = g_watch_n.load();
    for (int i = 0; i < n; i++)
        if (g_watch_key[i].load() == key) return;
    if (n >= kWatchMax) return;
    g_watch_key[n].store(key);
    g_watch_ms[n].store(0);
    g_watch_n.store(n + 1);
    g_watch_added.store(true);  // textures keyed before (as 0) are keyed again at the next Update
}

bool DrawnWithin(uint64_t key, uint32_t ms) {
    int n = g_watch_n.load();
    for (int i = 0; i < n; i++)
        if (g_watch_key[i].load() == key) {
            int64_t at = g_watch_ms[i].load();
            return at && WatchNowMs() - at <= int64_t(ms);
        }
    return false;
}

namespace {
std::mutex g_box_lock;
std::vector<uint64_t> g_box_keys;                      // keys whose draws are boxed
std::map<uint64_t, std::vector<DrawBox>> g_boxes_now;  // this frame's, so far
std::map<uint64_t, std::vector<DrawBox>> g_boxes_last; // the last whole frame's
std::atomic<int> g_box_n{0};
}  // namespace

void WatchBoxes(uint64_t key) {
    Watch(key);
    std::lock_guard l(g_box_lock);
    if (std::find(g_box_keys.begin(), g_box_keys.end(), key) == g_box_keys.end()) g_box_keys.push_back(key);
    g_box_n = int(g_box_keys.size());
}

std::vector<DrawBox> DrawnBoxes(uint64_t key) {
    std::lock_guard l(g_box_lock);
    auto it = g_boxes_last.find(key);
    return it == g_boxes_last.end() ? std::vector<DrawBox>{} : it->second;
}

bool DrawBoxWanted(uint64_t key) {
    if (!key || !g_box_n.load()) return false;
    std::lock_guard l(g_box_lock);
    return std::find(g_box_keys.begin(), g_box_keys.end(), key) != g_box_keys.end();
}

void AddDrawBox(uint64_t key, const DrawBox& box) {
    std::lock_guard l(g_box_lock);
    auto& v = g_boxes_now[key];
    if (v.size() < 256) v.push_back(box);
}

void EndFrameBoxes() {
    if (!g_box_n.load()) return;
    std::lock_guard l(g_box_lock);
    g_boxes_last.swap(g_boxes_now);
    g_boxes_now.clear();
}

void Drawn(uint64_t key) {
    if (!key) return;
    int n = g_watch_n.load();
    for (int i = 0; i < n; i++)
        if (g_watch_key[i].load() == key) g_watch_ms[i].store(WatchNowMs());
}

uint64_t Key(const TextureDesc& d, const FormatInfo& fi, const uint8_t* guest, const uint32_t* palette) {
    if (!Replacing() && !g.set.dumping && !(g.set.replacing && g.any_makers) && !g_watch_n.load()) return 0;
    // cube maps, volumes and depth stay the console's; linear ones are movie frames and the game's own copies
    if (d.cube || d.depth > 1 || d.linear || UploadFormat(fi.host) == DXGI_FORMAT_UNKNOWN) return 0;
    uint32_t shape[] = {d.format, d.width, d.height};
    uint64_t key = Hash(guest, LevelSize(d, 0), Hash(shape, sizeof(shape)));
    if (palette) key = Hash(palette, kPaletteBytes, key);
    return key ? key : 1;
}

void Dump(uint64_t key, const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    if (!key || !g.set.dumping || g.files.count(key)) return;
    {
        std::lock_guard l(g.lock);
        if (!g.dumped.insert(key).second) return;
    }
    bool dds = g.set.format == kDumpDds;
    fs::path path = g.dump_dir / DumpName(key, d, dds ? "dds" : "png");
    Post([path, dds, img = Decode(d, guest, palette)] {
        if (dds) {
            WriteDds(path, img);
        } else {
            WritePng(path, img);
        }
    });
}

void AddMaker(uint64_t key, const char* file, MakeFn make) {
    std::lock_guard l(g.lock);
    auto& list = g.makers[key];
    for (Pack::Maker& m : list)
        if (m.file == file) {
            m.make = make;
            return;
        }
    list.push_back({file, make});
    g.any_makers = true;
}

void MakeOne(const fs::path& path, MakeFn make, std::shared_ptr<Image> shared);

void Make(uint64_t key, const TextureDesc& d, const uint8_t* guest, const uint32_t* palette) {
    if (!key || !g.any_makers || !g.set.replacing || g.pack_dir.empty()) return;
    // each image made from this texture (several: one per screen shape, Rainbow Six 3's scope), each once
    std::vector<std::pair<fs::path, MakeFn>> todo;
    {
        std::lock_guard l(g.lock);
        auto it = g.makers.find(key);
        if (it == g.makers.end()) return;
        for (Pack::Maker& m : it->second) {
            if (m.done) continue;
            m.done = true;
            fs::path path = g.pack_dir / fs::path(m.file);  // ASCII names
            std::error_code ec;
            if (!fs::exists(path, ec)) todo.emplace_back(path, m.make);
        }
    }
    if (todo.empty()) return;
    auto img = std::make_shared<Image>(Decode(d, guest, palette));
    // the image of a group that is on first, listed as soon as it is made; the others after (measured ~90 ms each)
    auto on = [](const fs::path& path) {
        std::string group = Utf8(path.parent_path().filename());
        if (group.empty() || group[0] != '@') return false;
        std::lock_guard l(g.groups_lock);
        auto it = g.groups.find(group.substr(1));
        return it != g.groups.end() && it->second;
    };
    std::stable_partition(todo.begin(), todo.end(), [&](const auto& t) { return on(t.first); });
    bool first_on = on(todo.front().first);
    for (size_t i = 0; i < todo.size(); i++) {
        MakeOne(todo[i].first, todo[i].second, img);
        if (i == 0 && first_on && todo.size() > 1) Post([] { g.made_now = std::max(g.made_now.load(), 1); });
    }
    Post([] { g.made_now = 2; });  // after them (one worker): listed at once, g.made then let go
}

void MakeOne(const fs::path& path, MakeFn make, std::shared_ptr<Image> shared) {
    Post([path, make, shared] {
        const Image& img = *shared;
        IWICImagingFactory* wic = Wic();
        std::vector<uint8_t> dds, bgra, out;
        ComPtr<IWICBitmapSource> src;
        ComPtr<IWICBitmap> made;
        uint32_t ow = 0, oh = 0;
        HRESULT hr = wic ? LevelZeroBitmap(wic, img, dds, src) : E_FAIL;
        if (SUCCEEDED(hr)) {
            bgra.resize(size_t(img.width) * img.height * 4);
            hr = src->CopyPixels(nullptr, img.width * 4, UINT(bgra.size()), bgra.data());
        }
        if (SUCCEEDED(hr) && !make(bgra.data(), img.width, img.height, out, ow, oh)) hr = E_FAIL;
        if (SUCCEEDED(hr) && out.size() < size_t(ow) * oh * 4) hr = E_FAIL;
        if (SUCCEEDED(hr)) {
            hr = wic->CreateBitmapFromMemory(ow, oh, GUID_WICPixelFormat32bppBGRA, ow * 4, UINT(out.size()), out.data(),
                                             &made);
        }
        std::error_code ec2;
        fs::create_directories(path.parent_path(), ec2);
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        WICPixelFormatGUID format = GUID_WICPixelFormat32bppBGRA;
        if (SUCCEEDED(hr)) hr = wic->CreateStream(&stream);
        if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path.c_str(), GENERIC_WRITE);
        if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
        if (SUCCEEDED(hr)) hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
        if (SUCCEEDED(hr)) hr = encoder->CreateNewFrame(&frame, nullptr);
        if (SUCCEEDED(hr)) hr = frame->Initialize(nullptr);
        if (SUCCEEDED(hr)) hr = frame->SetSize(ow, oh);
        if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&format);
        if (SUCCEEDED(hr)) hr = frame->WriteSource(made.Get(), nullptr);
        if (SUCCEEDED(hr)) hr = frame->Commit();
        if (SUCCEEDED(hr)) hr = encoder->Commit();
        if (FAILED(hr)) LOGE("texture pack: %s not made (0x%08lx)", Utf8(path).c_str(), static_cast<unsigned long>(hr));
        else {
            LOGR("texture pack: made %s", Utf8(path).c_str());
            Image kept;
            kept.format = DXGI_FORMAT_B8G8R8A8_UNORM;
            kept.width = ow;
            kept.height = oh;
            kept.levels.push_back({std::move(out), ow * 4});
            AddMipmaps(kept);
            std::lock_guard l(g.lock);
            g.made[path.lexically_normal().wstring()] = std::move(kept);  // as listed: backslashes
        }
    });
}

Lookup Take(uint64_t key, Image& out) {
    auto file = g.files.find(key);
    if (!g.set.replacing || file == g.files.end()) return Lookup::None;
    uint32_t revision = 0;
    {
        std::lock_guard l(g.lock);
        auto it = g.loaded.find(key);
        if (it != g.loaded.end()) {
            if (!it->second) return Lookup::None;
            out = std::move(*it->second);
            g.loaded.erase(it);
            return Lookup::Ready;
        }
        auto kept = g.grouped.find(file->second.wstring());
        if (kept != g.grouped.end()) {
            out = kept->second;
            return Lookup::Ready;
        }
        if (!g.asked.insert(key).second) return Lookup::Loading;
        revision = g.revision;
    }
    Post([key, path = file->second, revision] { Load(key, path, revision); });
    return Lookup::Loading;
}

}  // namespace gpu::texturedumper
